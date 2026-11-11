#include "args.h"
#include "backends/backend.h"
#include "backends/remote_memory.h"
#include "commpass.h"
#include "fatal.h"
#include "fd_core.h"
#include "mem/arena_geometry.h"
#include "mem/buffered_arena.h"
#include "meta/condition.h"
#include "meta/update.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fmt/format.h>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

/*
 * fd: the failure detectors, one program. The paper's twenty detector programs spanned one design space. They are
 * twenty flag sets of this one (`fd::VARIANTS` in fd_core.h), each reproducing its program's record lines exactly
 * (docs/internal/reference/records.md). It shows crons, routines, the one-sided planes, the kernel-side routines and
 * the timeout handle, one plane per flag. Run: `fd <flags> <iface> <backend> <hb> <x> <run_s|die_after_ms> name=ip
 * name=ip ...`. `<hb>` is the heartbeat interval and `<x>` the window: the check period, or the timeout. It prints
 * `FD-CONFIG`, then `FD-SUSPECT` or the `FD-FP-*` lines of a probe.
 */

// The flags.
//
// `--topology ring|all`:
// - ring: a Ukharon ring. A node heartbeats to its successor and monitors its predecessor.
// - all: FiDe's all-to-all. A node heartbeats to and monitors every other node.
//
// `--plane send|mcast|write|read|xdp|xdp-timer|register`, how the heartbeat travels:
// - send: a two-sided send.
// - mcast: one multicast.
// - write: a one-sided RDMA WRITE into the monitor's passive slot.
// - read: a local store the monitor READs.
// - xdp: a kernel-side (XDP) receive that stamps shared State.
// - xdp-timer: the fully kernel-resident bpf_timer detector.
// - register: one word register per node, written by its owner and read by the monitor.
//
// `--detect freeze|deadline|read-twice|lib-timeout|kernel-timer`, the rule:
// - freeze: the polled freeze rule (the counter did not advance across a check window).
// - deadline: a deadline on the last arrival or counter change.
// - read-twice: the paper's same-value-twice on consecutive READs.
// - lib-timeout: the instance's timeout (by its handle), re-armed by every heartbeat.
// - kernel-timer: the kernel timer's expiry.
//
// `--probe`: the false-positive probe. It counts every would-be suspicion and keeps monitoring. Its intervals are
// microseconds and it runs for run_s seconds, then prints FD-GAP-HIST and FD-FP-SUMMARY and exits. Without the flag
// the detector is operational: millisecond intervals, suspect once, broadcast FAILURE, optionally SIGKILL itself
// after die_after_ms.
//
// `--sender single|threads`: the heartbeat cron alone, or the paper's threaded model. The threaded model has
// separate crons for the heartbeat and a 100 ms Cristian clock-probe channel (FD-PROBE), both timers of the one loop
// thread. No thread is started: `threads` is the paper's word for that model, kept for its records.
//
// `--notify unicast|mcast`: the FAILURE notice. When absent it is derived: the write, read and register planes
// multicast, the others unicast.
//
// `--hb-send mcast`: the xdp plane's heartbeat leaves as one multicast (fide_pure_fp).
//
// Operational: <hb_ms> <check_ms|timeout_ms> <die_after_ms>, fractional ms, die_after_ms 0 = never.
// Probe: <hb_us> <check_us|timeout_us> <run_s>. The same peer list goes to every node, and a node's index is its
// position in it.
//
// Environment:
// - FD_ISOLATION=none|balanced|high
// - FD_POWER=auto|high|balanced|low
// - FD_CORES=1,2-3
// - FD_QUEUES=n
// - FD_KERNEL_CORES=ignore|prefer|require (probes)
// - COMMPASS_UDP_MULTICAST_GROUP: a group for the UDP backend to join
// - COMMPASS_RDMA_MULTICAST=off (the mcast plane: force the unicast fan-out)
//
// A flag set that no row of the table has is a usage error. The program prints the table and exits with 1.

using namespace commpass;
using namespace commpass::system;
using namespace commpass::net;
using namespace std::chrono_literals;
using commpass::backends::Kind;
using ukharon::FdState;
using ukharon::make_state;
using ukharon::mark_failed;
using ukharon::MsgType;
using ukharon::predecessor_frozen;
using ukharon::predecessor_of;
using ukharon::probe_sample;
using ukharon::real_ns;
using ukharon::steady_ns;
using ukharon::successor_of;
using ukharon::UkharonMessage;

namespace {

/**
 * The xdp planes' kernel/userspace shared state. The m-th monitored peer's XDP program stamps slot m (the ring
 * monitors one peer: slot 0). The xdp-timer plane's kernel timer counts in `fp_count`. User space reads. One named
 * scalar per slot: the DSL addresses fields by member pointer.
 */
struct FdShared : commpass::State {
  std::uint64_t heartbeat0{0};
  std::uint64_t heartbeat1{0};
  std::uint64_t heartbeat2{0};
  std::uint64_t heartbeat3{0};
  std::uint64_t heartbeat4{0};
  std::uint64_t heartbeat5{0};
  std::uint64_t heartbeat6{0};
  std::uint64_t heartbeat7{0};
  std::uint64_t fp_count{0};

  FdShared() = default;
};

/** The most peers an xdp plane monitors: one state slot each. */
constexpr std::size_t MAX_XDP_PEERS = 8;

/** The m-th monitored peer's slot in the state, as a member pointer. */
constexpr std::array<std::uint64_t FdShared::*, MAX_XDP_PEERS> HEARTBEAT_SLOT = {
    &FdShared::heartbeat0, &FdShared::heartbeat1, &FdShared::heartbeat2, &FdShared::heartbeat3,
    &FdShared::heartbeat4, &FdShared::heartbeat5, &FdShared::heartbeat6, &FdShared::heartbeat7};

/** Nanoseconds per millisecond, for the operational intervals' parse. */
constexpr double NS_PER_MS = 1e6;

/** The positional words after the flags, as offsets from the first. */
enum Word : int { IFACE = 0, BACKEND = 1, HEARTBEAT = 2, WINDOW = 3, RUN_OR_DIE = 4, PEERS = 5 };

/** The fewest peers a detector needs. */
constexpr std::size_t MIN_PEERS = 2;

/** The one-sided planes' passive slots per node: writer w stamps slot 2w, and the odd slots stay unused. The paper's
 * runs had this layout, from an arena whose odd slots were not 8-byte aligned. This arena starts every slot on a cache
 * line, and the layout is kept. */
constexpr std::size_t SLOTS_PER_NODE = 2;

/** An operational detector busy-waits below this heartbeat interval and lets Policy::AUTO pick above it. */
constexpr auto BUSY_WAIT_BELOW = 1ms;

/** The probes print a running FD-FP-COUNT this often. */
constexpr std::uint64_t FP_COUNT_EVERY_S = 5;

/** Seconds per minute, for the summary's rate. */
constexpr double SECONDS_PER_MINUTE = 60.0;

/** The threaded sender's Cristian clock-probe period. */
constexpr auto CLOCK_PROBE_EVERY = 100ms;

/** The deadline probes' detector tick: a fine busy tick samples the continuous deadline. */
constexpr auto DETECTOR_TICK = 10us;

/** The passive slot node `index` stamps on the one-sided planes. */
constexpr std::size_t passive_slot_of(std::uint32_t index) noexcept {
  return SLOTS_PER_NODE * index;
}

/** How often a skipped register tick is said after the first. */
constexpr std::size_t SKIPPED_TICKS_EVERY = 100;

/** What a batch of the register plane waits for. It holds one operation, a write or a read, so one success completes
 * it. */
constexpr std::size_t ONE_SUCCESS = 1;

/** The isolation level's word in FD-CONFIG. */
const char *isolation_name(system::IsolationLevel level) {
  switch (level) {
    case system::IsolationLevel::NONE: return "none";
    case system::IsolationLevel::BALANCED: return "balanced";
    case system::IsolationLevel::HIGH_PERFORMANCE: return "high";
  }
  return "none";
}

/** The steady clock now, as the signed nanoseconds the arrival fields hold. */
std::int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <flags> <iface> <backend> <hb> <x> <run_s|die_after_ms> name=ip name=ip ... (>= 2 peers)\n"
    "  operational (no --probe): <hb_ms> <check_ms|timeout_ms> <die_after_ms>  (fractional ms; die_after_ms 0 = never)\n"
    "  probe (--probe):          <hb_us> <check_us|timeout_us> <run_s>\n"
    "  env: FD_ISOLATION=none|balanced|high; FD_KERNEL_CORES=ignore|prefer|require (probes); FD_POWER=auto|high|balanced|low; FD_CORES=1,2-3; FD_QUEUES=n; COMMPASS_RDMA_MULTICAST=off (the mcast plane)\n";

/** The command line, parsed and checked against the variant table. */
struct Config {
  const fd::Variant *variant{nullptr};
  std::string iface;
  std::optional<Kind> backend;
  std::string heartbeat_argument;  ///< the interval words as given, printed verbatim in the records
  std::string window_argument;
  std::chrono::nanoseconds heartbeat{0};

  /** The second interval, the window: the freeze rule's check period, or the deadline rules' timeout. */
  std::chrono::nanoseconds window{0};
  std::chrono::nanoseconds die_after{0};
  unsigned long run_s{0};
  Commpass::RemoteNodesList peers;
};

/** Parses an operational interval: fractional milliseconds, above zero. Throws `examples::args::Usage` otherwise. */
std::chrono::nanoseconds parse_ms(const char *argument) {
  const auto milliseconds = examples::args::parse_number<double>(argument, "an interval in ms");
  if (milliseconds <= 0.0) {
    throw examples::args::Usage("intervals must be > 0 ms");
  }
  return std::chrono::nanoseconds(std::llround(milliseconds * NS_PER_MS));
}

/** Parses a probe's interval: whole microseconds, above zero. Throws `examples::args::Usage` otherwise. */
std::chrono::nanoseconds parse_us(const char *argument) {
  const auto microseconds = examples::args::parse_number<long long>(argument, "an interval in whole us");
  if (microseconds <= 0) {
    throw examples::args::Usage("intervals must be > 0 us");
  }
  return std::chrono::microseconds(microseconds);
}

/**
 * Parses the command line: the flags against the table, the interface and the backend, the intervals in the mode's
 * unit, the run length or the self-kill delay, the peers. It then checks the plane's bounds. Throws
 * `std::invalid_argument` on a flag set no row of the table has or a bad flag word, and `examples::args::Usage` on a
 * bad positional.
 */
Config parse(int argc, char **argv) {
  Config config;
  std::size_t flag_words = 0;
  const fd::Flags flags = fd::parse_flags(examples::args::words_from(argc, argv, 1), flag_words);
  config.variant = fd::lookup(flags);
  if (config.variant == nullptr) {
    throw std::invalid_argument("no variant has the flag set `" + fd::flag_string(flags) + "`; the sets are:\n"
                                + fd::variants_help());
  }

  const int first_positional = 1 + static_cast<int>(flag_words);
  if (argc < first_positional + PEERS + static_cast<int>(MIN_PEERS)) {
    throw examples::args::Usage("missing words after the flags");
  }
  config.iface = argv[first_positional + IFACE];

  // The backend word, checked against the plane where the word alone already decides.
  config.backend = examples::args::parse_backend(argv[first_positional + BACKEND]);
  const bool one_sided = flags.plane == fd::Plane::WRITE || flags.plane == fd::Plane::READ;
  const bool xdp = flags.plane == fd::Plane::XDP || flags.plane == fd::Plane::XDP_TIMER;
  if (one_sided && config.backend.has_value() && *config.backend != Kind::RDMA) {
    throw examples::args::Usage("one-sided heartbeats are RDMA-only: backend must be rdma|auto");
  }
  if (xdp && config.backend.has_value() && *config.backend == Kind::RDMA) {
    throw examples::args::Usage(
        "kernel-side routines need an XDP hook: backend must be udp|afxdp|auto (RDMA has none)");
  }

  // The two intervals in the unit of the mode. Then the run length of a probe, or the self-kill delay.
  config.heartbeat_argument = argv[first_positional + HEARTBEAT];
  config.window_argument = argv[first_positional + WINDOW];
  if (flags.probe) {
    config.heartbeat = parse_us(argv[first_positional + HEARTBEAT]);
    config.window = parse_us(argv[first_positional + WINDOW]);
    // At least one second: a probe of zero seconds would divide fp_per_min by zero.
    config.run_s =
        static_cast<unsigned long>(examples::args::parse_count(argv[first_positional + RUN_OR_DIE], "run_s", 1));
  } else {
    config.heartbeat = parse_ms(argv[first_positional + HEARTBEAT]);
    config.window = parse_ms(argv[first_positional + WINDOW]);
    // 0 means "never self-kill" (every non-victim node of a run), so unlike the intervals it must accept 0.
    const auto die_ms = examples::args::parse_number<double>(argv[first_positional + RUN_OR_DIE], "die_after_ms");
    if (die_ms < 0.0) {
      throw examples::args::Usage("die_after_ms must be >= 0");
    }
    config.die_after = std::chrono::nanoseconds(std::llround(die_ms * NS_PER_MS));
  }

  // The peers, within the plane's bounds.
  config.peers =
      examples::args::parse_peers(examples::args::words_from(argc, argv, first_positional + PEERS), MIN_PEERS);
  const std::size_t peer_count = config.peers.size();
  // The landing slots of the arena the instance will build: fd sets no Options::arena, so the default geometry's.
  const std::size_t landing_slots = mem::ArenaGeometry{}.landing_slots;
  if (one_sided && SLOTS_PER_NODE * peer_count > landing_slots) {
    throw examples::args::Usage("one-sided heartbeats take " + std::to_string(SLOTS_PER_NODE)
                                + " landing slots per node; max " + std::to_string(landing_slots / SLOTS_PER_NODE)
                                + " nodes");
  }
  if (xdp && flags.topology == fd::Topology::ALL && peer_count > MAX_XDP_PEERS) {
    throw examples::args::Usage("one state slot per monitored peer; max " + std::to_string(MAX_XDP_PEERS) + " nodes");
  }

  return config;
}

/**
 * The per-peer bookkeeping of a monitor, indexed by peer position. Every field is single-writer: the routine
 * stamps the arrival fields, the cron that samples a plane owns the rest, both on the one loop thread. Only `fp` and
 * the histogram are read off the loop thread, by the probe timer's thread; the other atomic fields need not be.
 */
struct Monitor {
  /** Arrival of the last heartbeat (send/mcast planes); 0 = none yet. */
  std::vector<std::atomic<std::int64_t>> last_heartbeat_ns;

  /** The same on CLOCK_REALTIME (the threaded shape prints it). */
  std::vector<std::atomic<std::uint64_t>> last_heartbeat_real_ns;
  std::vector<std::atomic<std::uint64_t>> counter;  ///< the highest heartbeat counter heard (send/mcast planes)
  std::vector<std::uint64_t> prev_seen;             ///< one-sided/xdp planes: the counter at the previous tick
  std::vector<std::uint64_t> last_change_ns;        ///< when it last advanced
  std::vector<std::uint64_t> prev_grid_value;       ///< the probes' freeze grid
  std::vector<std::uint64_t> grid_start_ns;
  std::vector<std::uint64_t> prev_read;  ///< the previous READ (read plane) or value read (the register probe)
  std::vector<std::int64_t> window_end;  ///< the deadline probes' re-arm watermark
  std::atomic<std::uint64_t> fp{0};      ///< false positives counted (probes)
  ukharon::GapHistogram gap_hist;

  /** The bookkeeping of a cluster of `n` nodes, the paper's symbol: one entry per peer in every table. */
  explicit Monitor(std::uint32_t n)
      : last_heartbeat_ns(n), last_heartbeat_real_ns(n), counter(n), prev_seen(n, 0), last_change_ns(n, 0),
        prev_grid_value(n, 0), grid_start_ns(n, 0), prev_read(n, 0), window_end(n, 0) {}
};

/**
 * Arms the self-kill: prints the planned time, then starts a thread that SIGKILLs this process at that deadline. The
 * printed line is the benchmark's kill timestamp, exact on the victim's own clock. The thread sleeps until the
 * deadline, with no busy-spin: a pre-kill spin would steal the heartbeat cron's core under isolation, and the victim
 * would stop heartbeating early.
 */
void arm_self_kill(std::chrono::nanoseconds after) {
  const auto deadline = std::chrono::steady_clock::now() + after;
  const auto after_ns = static_cast<std::uint64_t>(after.count());
  std::cout << fd::death_planned_line(real_ns() + after_ns, steady_ns() + after_ns) << '\n' << std::flush;
  std::thread([deadline] {
    std::this_thread::sleep_until(deadline);
    kill(getpid(), SIGKILL);
  }).detach();
}

/**
 * One run of the detector over an initialised instance: the configuration, this node's place in the ring or the
 * all-to-all set, the shared state and the monitor. Each plane's steps are methods. Every cron and routine runs on
 * the instance's loop, so every field but the probe timer's atomics is single-writer.
 */
class Detector {
 public:
  /** Works out this node's place (its index, its ring neighbours, the peers it monitors) and the heartbeat policy, and
   * builds the state and the monitor. */
  Detector(Commpass &instance, const Config &config, system::IsolationLevel isolation)
      : m_instance(instance), m_backend(instance.backend()), m_memory(instance.backend().remote_memory()),
        m_config(config), m_variant(*config.variant), m_flags(config.variant->flags),
        m_ring(m_flags.topology == fd::Topology::RING), m_probe(m_flags.probe),
        m_n(static_cast<std::uint32_t>(config.peers.size())), m_token(m_variant.token), m_isolation(isolation),
        m_name(instance.local_system().name()),
        m_my_index(static_cast<std::uint32_t>(examples::args::index_of(config.peers, m_name))),
        m_successor_index(successor_of(m_my_index, m_n)), m_predecessor_index(predecessor_of(m_my_index, m_n)),
        m_links(m_ring ? 1 : m_n - 1), m_backend_name(backends::to_string(instance.backend_kind())),
        m_state(std::make_shared<FdState>(make_state(m_my_index, m_n))), m_monitor(std::make_shared<Monitor>(m_n)),
        // Probes busy-wait throughout (a sleep-based wait adds its own wakeup jitter, which manufactures false
        // positives); the operational detectors busy-wait below BUSY_WAIT_BELOW and let AUTO pick above.
        m_heartbeat_policy((m_probe || config.heartbeat < BUSY_WAIT_BELOW) ? async::Policy::HIGH_THROUGHPUT
                                                                           : async::Policy::AUTO),
        m_window_ns(config.window.count()) {
    // Every peer's position, looked up once: the heartbeat crons name their targets on every tick.
    m_positions.reserve(m_n);
    for (const auto &[name, address] : config.peers) {
      m_positions.push_back(name == m_name ? m_instance.cluster().self() : m_instance.cluster().position(name));
    }

    // The peers this node watches: the predecessor, or everyone else.
    if (m_ring) {
      m_monitored.push_back(m_predecessor_index);
    } else {
      for (std::uint32_t peer = 0; peer < m_n; ++peer) {
        if (peer != m_my_index) {
          m_monitored.push_back(peer);
        }
      }
    }
  }

  /**
   * Checks the resolved backend against the plane, prints the banner and the FD-CONFIG line, and registers an
   * operational detector's FAILURE routine. It then runs the plane's steps and the loop.
   * \return the exit code: 0 once the loop has returned, 1 when the resolved backend or the cluster cannot carry the
   *         plane, 2 when no plane matched
   */
  int run() {
    const bool one_sided = m_flags.plane == fd::Plane::WRITE || m_flags.plane == fd::Plane::READ;
    const bool xdp = m_flags.plane == fd::Plane::XDP || m_flags.plane == fd::Plane::XDP_TIMER;
    if (one_sided && m_memory == nullptr) {
      std::cerr << "fd: one-sided heartbeats need a backend with remote memory (RDMA); the resolved backend is "
                << m_backend_name << '\n';
      return 1;
    }
    if (xdp && !m_instance.is_kernel_action_supported()) {
      std::cerr << "fd: kernel-side routines need an XDP hook; the resolved backend is " << m_backend_name << '\n';
      return 1;
    }

    print_banner();
    if (!m_probe) {
      register_failure_routine();
    }

    // The plane's steps; each returns once its loop has.
    if (m_flags.plane == fd::Plane::SEND || m_flags.plane == fd::Plane::MULTICAST) {
      return run_message_plane();
    }
    if (m_flags.plane == fd::Plane::WRITE || xdp) {
      return run_local_counter_plane();
    }
    if (m_flags.plane == fd::Plane::READ) {
      return run_read_plane();
    }
    if (m_flags.plane == fd::Plane::REGISTER) {
      return run_register_plane();
    }

    std::cerr << "fd: no plane matched (table and program disagree)\n";
    return 2;
  }

 private:
  // --- shared by the planes ---

  /** The position of peer `index` in the list, cached at construction. This node's own entry is `self()`. */
  [[nodiscard]] net::Position position_of(std::uint32_t index) const { return m_positions[index]; }

  /** Prints an operational detector's banner (the ring's neighbours, or the all-to-all set), then the FD-CONFIG line
   * every variant prints. */
  void print_banner() const {
    if (!m_probe) {
      if (m_ring) {
        std::cout << m_name << ": ring index " << m_my_index << "/" << m_n
                  << " succ=" << m_config.peers[m_successor_index].first
                  << " pred=" << m_config.peers[m_predecessor_index].first << " backend " << m_backend_name << '\n';
      } else {
        std::cout << m_name << ": fide index " << m_my_index << "/" << m_n
                  << (m_flags.plane == fd::Plane::WRITE ? " (all-to-all, one-sided)" : " (all-to-all)") << " backend "
                  << m_backend_name << '\n';
      }
    }

    std::cout << fd::config_line(m_variant,
                                 {.node = m_name,
                                  .index = m_my_index,
                                  .n = m_n,
                                  .heartbeat_argument = m_config.heartbeat_argument,
                                  .window_argument = m_config.window_argument,
                                  .links = m_links,
                                  .isolation = isolation_name(m_isolation),
                                  .backend = m_backend_name,
                                  .t_real_ns = real_ns(),
                                  .t_steady_ns = steady_ns()})
              << '\n';
  }

  /**
   * Acts on an operational detector's suspicion: marks the peer dead, tells the survivors and prints the FD-SUSPECT
   * line. The timestamps are snapshotted before the notice goes out, so a heartbeat arriving mid-detection cannot make
   * the freeze look negative.
   */
  void suspect(std::uint32_t peer, std::uint64_t now_steady, std::uint64_t last_heartbeat_steady,
               std::uint64_t last_heartbeat_real, std::uint64_t predecessor_heartbeat, bool read_error) {
    const std::uint64_t t_real = real_ns();
    mark_failed(*m_state, peer);
    // On the one-sided and xdp planes the cron stores the sampled counter here: it owns the field. On the
    // send/mcast planes the routine owns it and the cron only reads it, so writing would add a race.
    if (m_ring && m_flags.plane != fd::Plane::SEND && m_flags.plane != fd::Plane::MULTICAST) {
      m_state->predecessor_heartbeat = predecessor_heartbeat;
    }

    // The FAILURE notice to the survivors.
    UkharonMessage notice{.type = MsgType::FAILURE,
                          .node_index = peer,
                          .counter = 0,
                          .t0_real = 0,
                          .t0_steady = 0,
                          .t_peer_real = 0};
    if (m_flags.notify == fd::Notify::MULTICAST) {
      m_backend.multicast(notice);  // one hardware multicast (the uKharon paper's UD-multicast notification path)
    } else {
      for (std::uint32_t other = 0; other < m_n; ++other) {
        if (other != m_my_index && other != peer) {
          m_backend.send(position_of(other), notice);
        }
      }
    }

    std::cout << fd::suspect_line(m_variant,
                                  {.predecessor = peer,
                                   .name = m_config.peers[peer].first,
                                   .t_real_ns = t_real,
                                   .t_steady_ns = now_steady,
                                   .last_heartbeat_real_ns = last_heartbeat_real,
                                   .last_heartbeat_steady_ns = last_heartbeat_steady,
                                   .predecessor_heartbeat = predecessor_heartbeat,
                                   .read_error = read_error})
              << '\n'
              << std::flush;
  }

  /**
   * Starts a probe's run timer, a thread of its own. It prints periodic counts so a killed run still has data, then
   * the histogram and the summary, and stops the loop. That makes `run()` return, and returning from `main` destroys
   * the instance. The destructors then restore the placement's cgroups, the queue's interrupt and the power state.
   * Ending with `std::_Exit` instead would leave the sibling cgroups narrowed, the NIC's interrupts moved and the
   * commpass cgroup behind. `current_fp` is the counter the variant counts in: user space, or the kernel's for
   * --detect kernel-timer, counted from the first heartbeat on.
   */
  void start_probe_timer(std::function<std::uint64_t()> current_fp) {
    std::thread([this, current_fp = std::move(current_fp)] {
      ukharon::boost_service_thread_priority();  // a SCHED_FIFO harness: outrank the spinners
      for (std::uint64_t second = 0; second < m_config.run_s; ++second) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if ((second + 1) % FP_COUNT_EVERY_S == 0) {
          std::cout << fd::fp_count_line(current_fp(), second + 1) << '\n' << std::flush;
        }
      }

      std::cout << m_monitor->gap_hist.dump_line(m_token.c_str(), m_links, m_config.run_s) << '\n' << std::flush;
      const std::uint64_t total = current_fp();
      std::cout << fd::fp_summary_line(
          m_variant,
          {.heartbeat_argument = m_config.heartbeat_argument,
           .window_argument = m_config.window_argument,
           .links = m_links,
           .fp = total,
           .elapsed_s = m_config.run_s,
           .fp_per_min = static_cast<double>(total) / static_cast<double>(m_config.run_s) * SECONDS_PER_MINUTE})
                << '\n'
                << std::flush;

      m_instance.stop();  // the loop returns, main returns, the instance's destructors restore the host
    }).detach();
  }

  /** The probes' user-space counter, for the probe timer. */
  [[nodiscard]] std::function<std::uint64_t()> user_fp() const {
    return [monitor = m_monitor] {
      return monitor->fp.load();
    };
  }

  /** Registers the routine for FAILURE notices: it marks the suspect dead and prints the arrival (idempotent on
   * re-delivery). */
  void register_failure_routine() {
    m_instance.receive<UkharonMessage>(
        [](net::Position, const UkharonMessage &message) { return message.type == MsgType::FAILURE; },
        [this](net::Position from, UkharonMessage &message) {
          const std::uint64_t t_real = real_ns();
          const std::uint64_t t_steady = steady_ns();
          if (message.node_index >= m_n || m_state->alive[message.node_index] == 0) {
            return;
          }
          mark_failed(*m_state, message.node_index);
          std::cout << fd::failure_receive_line(message.node_index, m_config.peers[message.node_index].first,
                                                m_instance.cluster().peer_entry(from).name, t_real, t_steady)
                    << '\n'
                    << std::flush;
        });
  }

  /**
   * Arms the end of the run, then runs the loop. A probe's run timer ends it, or an operational victim's self-kill. An
   * operational node that is no victim runs until it is killed.
   * \return 0, the exit code of a run whose loop returned
   */
  int arm_end_and_run() {
    if (m_probe) {
      start_probe_timer(user_fp());
    } else if (m_config.die_after.count() > 0) {
      arm_self_kill(m_config.die_after);
    }
    m_instance.run();
    return 0;
  }

  // --- the message planes ---

  /**
   * Runs the send and mcast planes: the heartbeat is a frame, and the monitor's routine stamps its arrival. It sets
   * up, in order:
   * - the library timeout of --detect lib-timeout;
   * - the heartbeat routine;
   * - the heartbeat cron, with the deadline rule's check under it;
   * - the freeze rule's check cron;
   * - the deadline probe's tick;
   * - the threaded sender's clock-probe channel.
   */
  int run_message_plane() {
    if (m_flags.detect == fd::Detect::LIB_TIMEOUT) {
      arm_library_timeout();
    }
    register_heartbeat_routine();
    start_message_heartbeat_cron();
    if (m_flags.detect == fd::Detect::FREEZE) {
      start_freeze_check_cron();
    }
    if (m_probe && m_flags.detect == fd::Detect::DEADLINE) {
      start_deadline_probe_tick();
    }
    if (m_flags.sender == fd::Sender::THREADS) {
      start_clock_probe_channel();
    }
    return arm_end_and_run();
  }

  /** Sends the heartbeat as a frame: one multicast, one unicast to the successor, or one unicast per other node. */
  void emit_message_heartbeat() {
    m_state->my_heartbeat += 1;
    UkharonMessage message{.type = MsgType::HEARTBEAT,
                           .node_index = m_my_index,
                           .counter = m_state->my_heartbeat,
                           .t0_real = 0,
                           .t0_steady = 0,
                           .t_peer_real = 0};

    if (m_flags.plane == fd::Plane::MULTICAST) {
      m_backend.multicast(message);
    } else if (m_ring) {
      m_backend.send(position_of(m_successor_index), message);
    } else {
      for (std::uint32_t peer = 0; peer < m_n; ++peer) {
        if (peer != m_my_index) {
          m_backend.send(position_of(peer), message);
        }
      }
    }
  }

  /**
   * Registers the library timeout of --detect lib-timeout (the instance's, kept by its handle) and stops it at once.
   * The first heartbeat arms it and every later one re-arms it. Its expiry is the suspicion.
   */
  void arm_library_timeout() {
    m_deadline = m_instance.timeout(m_config.window, async::Policy::AUTO, [this] {
      if (m_state->alive[m_predecessor_index] == 0) {
        return;
      }
      const std::uint64_t last_real = m_state->last_heartbeat_real_ns;
      const std::uint64_t last_steady = m_state->last_heartbeat_steady_ns;
      suspect(m_predecessor_index, steady_ns(), last_steady, last_real, m_state->predecessor_heartbeat, false);
    });
    m_deadline->stop();
  }

  /**
   * Registers the routine every heartbeat frame lands in (\see on_heartbeat).
   */
  void register_heartbeat_routine() {
    m_instance.receive<UkharonMessage>(
        [](net::Position, const UkharonMessage &message) { return message.type == MsgType::HEARTBEAT; },
        [this](net::Position, UkharonMessage &message) { on_heartbeat(message); });
  }

  /** Takes a heartbeat frame: stamps the sender's arrival and keeps its counter monotonic. Under --detect lib-timeout
   * it re-arms the library timeout. The ring drops a frame that is not from its predecessor. The deadline probes take
   * their gap histogram here, from the arrivals themselves. */
  void on_heartbeat(const UkharonMessage &message) {
    const std::uint32_t peer = message.node_index;
    if (peer >= m_n || (m_ring && peer != m_predecessor_index)) {
      return;
    }

    // The arrival and the counter, per peer.
    const std::int64_t now = steady_now_ns();
    const std::int64_t prev = m_monitor->last_heartbeat_ns[peer].load(std::memory_order_relaxed);
    if (m_probe && m_flags.detect == fd::Detect::DEADLINE && prev != 0) {
      m_monitor->gap_hist.add(static_cast<std::uint64_t>(now - prev));
    }
    m_monitor->last_heartbeat_ns[peer].store(now, std::memory_order_relaxed);
    m_monitor->last_heartbeat_real_ns[peer].store(real_ns(), std::memory_order_relaxed);
    const std::uint64_t seen = std::max(m_monitor->counter[peer].load(std::memory_order_relaxed), message.counter);
    m_monitor->counter[peer].store(seen, std::memory_order_relaxed);

    if (m_ring) {
      // Monotonic: a delayed heartbeat cannot undo a newer one.
      m_state->predecessor_heartbeat = std::max(m_state->predecessor_heartbeat, message.counter);
      m_state->last_heartbeat_steady_ns = static_cast<std::uint64_t>(now);
      m_state->last_heartbeat_real_ns = m_monitor->last_heartbeat_real_ns[peer].load(std::memory_order_relaxed);
    }
    if (m_flags.detect == fd::Detect::LIB_TIMEOUT) {
      assert(m_deadline.has_value() && "created at start for this rule");
      m_deadline->reset();  // the first heartbeat arms it, every later one re-arms it
    }
  }

  /** Starts the heartbeat cron. An operational deadline detector checks every monitored arrival after its own
   * heartbeat. */
  void start_message_heartbeat_cron() {
    if (!m_probe && m_flags.detect == fd::Detect::DEADLINE) {
      // One sender: heartbeat, then every monitored deadline, then the broadcast.
      m_instance.cron(m_config.heartbeat, m_heartbeat_policy, [this] {
        emit_message_heartbeat();
        const std::uint64_t now = steady_ns();
        for (const std::uint32_t peer : m_monitored) {
          if (m_state->alive[peer] == 0) {
            continue;
          }
          const std::int64_t last = m_monitor->last_heartbeat_ns[peer].load(std::memory_order_relaxed);
          if (last == 0 || static_cast<std::int64_t>(now) - last < m_window_ns) {
            continue;
          }
          suspect(peer, now, static_cast<std::uint64_t>(last),
                  m_monitor->last_heartbeat_real_ns[peer].load(std::memory_order_relaxed),
                  m_monitor->counter[peer].load(std::memory_order_relaxed), false);
        }
      });
    } else {
      m_instance.cron(m_config.heartbeat, m_heartbeat_policy, [this] { emit_message_heartbeat(); });
    }
  }

  /**
   * Starts the check cron: the freeze rule on the predecessor's counter, at an interval longer than the heartbeat's.
   * An operational detector suspects once. A probe counts and keeps monitoring, with the gap histogram sampled on this
   * grid (an advance is only seen at a check tick).
   */
  void start_freeze_check_cron() {
    m_instance.cron(m_config.window, m_probe ? async::Policy::HIGH_THROUGHPUT : async::Policy::AUTO, [this] {
      if (!m_probe && m_state->alive[m_predecessor_index] == 0) {
        return;
      }
      if (m_state->predecessor_heartbeat == 0) {
        return;  // warm-up: no heartbeat heard yet
      }

      // The counter advanced: a probe takes the gap since the last advance it saw.
      if (!predecessor_frozen(*m_state)) {
        if (m_probe) {
          const std::uint64_t now = steady_ns();
          if (m_monitor->last_change_ns[m_predecessor_index] != 0) {
            m_monitor->gap_hist.add(now - m_monitor->last_change_ns[m_predecessor_index]);
          }
          m_monitor->last_change_ns[m_predecessor_index] = now;
        }
        return;
      }

      // The counter stood still for a window: a probe counts it, a detector suspects.
      if (m_probe) {
        m_monitor->fp.fetch_add(1, std::memory_order_relaxed);
        return;
      }
      const std::uint64_t last_real = m_state->last_heartbeat_real_ns;
      const std::uint64_t last_steady = m_state->last_heartbeat_steady_ns;
      suspect(m_predecessor_index, steady_ns(), last_steady, last_real, m_state->predecessor_heartbeat, false);
    });
  }

  /**
   * Starts the deadline probe's detector as a cron (pinned under isolation like the others): a fine busy tick samples
   * the continuous deadline. `arm = max(last heartbeat, previous window end)`. A full window past `arm` with no newer
   * heartbeat is one false positive. The window then advances by its length, so a longer silence counts as several
   * empty windows.
   */
  void start_deadline_probe_tick() {
    m_instance.cron(DETECTOR_TICK, async::Policy::HIGH_THROUGHPUT, [this] {
      const std::int64_t now = steady_now_ns();
      for (const std::uint32_t peer : m_monitored) {
        const std::int64_t last_heartbeat = m_monitor->last_heartbeat_ns[peer].load(std::memory_order_relaxed);
        if (last_heartbeat == 0) {
          continue;
        }
        const std::int64_t arm = std::max(last_heartbeat, m_monitor->window_end[peer]);
        if (now - arm >= m_window_ns) {
          m_monitor->fp.fetch_add(1, std::memory_order_relaxed);
          m_monitor->window_end[peer] = arm + m_window_ns;
        }
      }
    });
  }

  /**
   * Starts the Cristian clock-probe channel (benchmark instrumentation): a low-rate round-robin exchange, echoed with a
   * fresh send (the reply carries the peer's clock, so it is not the received frame). Its cron and the heartbeat's
   * are separate timers of the one loop.
   */
  void start_clock_probe_channel() {
    // The peer's side: every probe is answered with this node's clock.
    m_instance.receive<UkharonMessage>(
        [](net::Position, const UkharonMessage &message) { return message.type == MsgType::PROBE; },
        [this](net::Position from, UkharonMessage &message) {
          UkharonMessage reply = message;
          reply.type = MsgType::PROBE_REPLY;
          reply.t_peer_real = real_ns();
          m_backend.send(from, reply);
        });

    // The prober's side: a reply to this node's probe is one FD-PROBE line.
    m_instance.receive<UkharonMessage>(
        [this](net::Position, const UkharonMessage &message) {
          return message.type == MsgType::PROBE_REPLY && message.node_index == m_my_index;
        },
        [this](net::Position from, UkharonMessage &message) {
          const auto sample = probe_sample(message, real_ns(), steady_ns());
          std::cout << fd::probe_line(m_instance.cluster().peer_entry(from).name, sample.offset_ns, sample.rtt_ns)
                    << '\n';
        });

    // The probe, to one peer after the other.
    const auto probe_target = std::make_shared<std::uint32_t>(0);
    m_instance.cron(CLOCK_PROBE_EVERY, async::Policy::AUTO, [this, probe_target] {
      *probe_target = (*probe_target + 1) % m_n;
      if (*probe_target == m_my_index) {
        *probe_target = (*probe_target + 1) % m_n;
      }
      UkharonMessage probe_message{.type = MsgType::PROBE,
                                   .node_index = m_my_index,
                                   .counter = 0,
                                   .t0_real = real_ns(),
                                   .t0_steady = steady_ns(),
                                   .t_peer_real = 0};
      m_backend.send(position_of(*probe_target), probe_message);
    });
  }

  // --- the local-counter planes ---

  /**
   * Runs the planes whose monitor samples a local counter: a passive slot the peer's NIC wrote (write), or shared State
   * the XDP program stamped (xdp, xdp-timer). On the write plane, writer w stamps slot 2w of the receiver's passive
   * area (\see SLOTS_PER_NODE). The default arena has 16 landing slots, so up to 8 nodes. The xdp planes stamp slot m
   * for the m-th monitored peer.
   */
  int run_local_counter_plane() {
    const bool xdp = m_flags.plane != fd::Plane::WRITE;
    if (xdp) {
      install_kernel_routines();
    }
    if (!m_probe) {
      start_local_counter_detector_cron();
      return arm_end_and_run();
    }

    start_local_counter_probe_cron();
    if (m_flags.plane == fd::Plane::XDP_TIMER) {
      // The summary reads the kernel's counter, from the first heartbeat of every monitored peer on. The kernel timer
      // runs from registration, so the windows before a peer's first heartbeat expire too. Those are the warm-up the
      // user-space rules skip. The baseline is read at the probe tick after the last first heartbeat. Up to one tick
      // of genuine expiries before it is therefore absorbed with the warm-up.
      const std::atomic_ref<std::uint64_t> kernel_fp(m_shared->fp_count);
      start_probe_timer([this, kernel_fp, baseline = std::optional<std::uint64_t>{}] mutable -> std::uint64_t {
        const std::uint64_t counted = kernel_fp.load(std::memory_order_relaxed);
        if (!baseline.has_value()) {
          for (std::size_t slot = 0; slot < m_monitored.size(); ++slot) {
            if (sample(slot) == 0) {
              return 0;  // warm-up: a monitored peer's first heartbeat not seen yet
            }
          }
          baseline = counted;
        }
        return counted - *baseline;
      });
    } else {
      start_probe_timer(user_fp());
    }

    m_instance.run();
    return 0;
  }

  /** Creates the xdp planes' state and installs one kernel-side routine per monitored peer: a receive that stamps its
   * slot, or the timeout detector. */
  void install_kernel_routines() {
    m_shared = m_instance.create_state<FdShared>();  // before the programs: it sizes the state map
    for (std::size_t slot = 0; slot < m_monitored.size(); ++slot) {
      const std::uint32_t peer = m_monitored[slot];
      // The numeric constants (message type, peer index) are baked into the format string: fmt's consteval checking
      // rejects runtime scalars as placeholder arguments. The member-pointer placeholders stay.
      const std::string heartbeat_condition =
          fmt::format("{{}} == {} && {{}} == {}", static_cast<int>(MsgType::HEARTBEAT), peer);
      if (m_flags.plane == fd::Plane::XDP) {
        m_instance.receive_kernel<UkharonMessage>(
            meta::Condition(fmt::runtime(heartbeat_condition), &UkharonMessage::type, &UkharonMessage::node_index),
            {U("{} = {}", HEARTBEAT_SLOT[slot], &UkharonMessage::counter)});
      } else {
        // The whole detector in two DSL lines. An arrival stamps the slot and re-arms the timer. An expiry counts one
        // false positive per silent window.
        m_instance.timeout_kernel<UkharonMessage>(
            m_config.window,
            meta::Condition(fmt::runtime(heartbeat_condition), &UkharonMessage::type, &UkharonMessage::node_index),
            /*expiry:*/ {U("{} = {} + 1", &FdShared::fp_count, &FdShared::fp_count)},
            /*packet:*/ {U("{} = {}", HEARTBEAT_SLOT[slot], &UkharonMessage::counter)});
      }
    }
  }

  /** The `slot`-th monitored peer's counter, read atomically: the state's slot (xdp) or the passive slot its NIC wrote
   * (write). */
  [[nodiscard]] std::uint64_t sample(std::size_t slot) const {
    if (m_shared) {
      return std::atomic_ref<std::uint64_t>((*m_shared).*HEARTBEAT_SLOT[slot]).load(std::memory_order_relaxed);
    }
    return std::atomic_ref<std::uint64_t>(m_memory->buffer(passive_slot_of(m_monitored[slot])).get<std::uint64_t>())
        .load(std::memory_order_relaxed);
  }

  /** Sends the heartbeat: a one-sided write into each monitor's passive slot (write), or a frame for the kernel (xdp
   * planes). */
  void emit_local_counter_heartbeat() {
    m_state->my_heartbeat += 1;

    // The write plane: the counter goes into this node's slot on every monitor.
    if (m_flags.plane == fd::Plane::WRITE) {
      if (m_ring) {
        m_memory->write(position_of(m_successor_index), passive_slot_of(m_my_index), m_state->my_heartbeat);
      } else {
        for (std::uint32_t peer = 0; peer < m_n; ++peer) {
          if (peer != m_my_index) {
            m_memory->write(position_of(peer), passive_slot_of(m_my_index), m_state->my_heartbeat);
          }
        }
      }
      return;
    }

    // The xdp planes: a frame, which the monitor's kernel-side routine reads.
    UkharonMessage message{.type = MsgType::HEARTBEAT,
                           .node_index = m_my_index,
                           .counter = m_state->my_heartbeat,
                           .t0_real = 0,
                           .t0_steady = 0,
                           .t_peer_real = 0};
    if (m_flags.heartbeat_send_multicast) {
      m_backend.multicast(message);
    } else if (m_ring) {
      m_backend.send(position_of(m_successor_index), message);
    } else {
      for (std::uint32_t peer = 0; peer < m_n; ++peer) {
        if (peer != m_my_index) {
          m_backend.send(position_of(peer), message);
        }
      }
    }
  }

  /** Starts the operational detector's cron, the one sender. It sends the heartbeat, then checks a deadline on each
   * monitored counter's last change (a local memory read), and suspects a peer past it. */
  void start_local_counter_detector_cron() {
    m_instance.cron(m_config.heartbeat, m_heartbeat_policy, [this] {
      emit_local_counter_heartbeat();
      const std::uint64_t now = steady_ns();
      for (std::size_t slot = 0; slot < m_monitored.size(); ++slot) {
        const std::uint32_t peer = m_monitored[slot];
        const std::uint64_t seen = sample(slot);
        if (seen != m_monitor->prev_seen[peer]) {  // it advanced: re-arm
          m_monitor->prev_seen[peer] = seen;
          m_monitor->last_change_ns[peer] = now;
          continue;
        }
        if (seen == 0 || m_monitor->last_change_ns[peer] == 0 || m_state->alive[peer] == 0) {
          continue;  // warm-up / already suspected
        }
        if (std::cmp_less(now - m_monitor->last_change_ns[peer], m_window_ns)) {
          continue;
        }
        suspect(peer, now, m_monitor->last_change_ns[peer], 0, seen, false);
      }
    });
  }

  /**
   * Starts the probes' cron. It sends the heartbeat, then adds each monitored counter's observed changes to the gap
   * histogram. Under --detect freeze it also applies the freeze rule on a check grid. The grid advances by whole
   * windows, so a long stall counts once per window. --detect kernel-timer leaves the counting to the kernel.
   */
  void start_local_counter_probe_cron() {
    m_instance.cron(m_config.heartbeat, async::Policy::HIGH_THROUGHPUT, [this] {
      emit_local_counter_heartbeat();
      for (std::size_t slot = 0; slot < m_monitored.size(); ++slot) {
        const std::uint32_t peer = m_monitored[slot];
        const std::uint64_t seen = sample(slot);
        if (seen == 0) {
          continue;  // warm-up: that peer's first heartbeat not seen yet
        }
        if (seen != m_monitor->prev_seen[peer]) {
          const std::uint64_t now = steady_ns();
          if (m_monitor->last_change_ns[peer] != 0) {
            m_monitor->gap_hist.add(now - m_monitor->last_change_ns[peer]);
          }
          m_monitor->last_change_ns[peer] = now;
          m_monitor->prev_seen[peer] = seen;
        }
        if (m_flags.detect == fd::Detect::FREEZE) {
          count_freeze_windows(peer, seen);
        }
      }
    });
  }

  /** Applies the freeze rule on a check grid. The first observation arms the peer's grid. Every whole window since
   * counts one false positive if the counter stood still. */
  void count_freeze_windows(std::uint32_t peer, std::uint64_t seen) {
    const std::uint64_t now = steady_ns();
    if (m_monitor->grid_start_ns[peer] == 0) {
      m_monitor->grid_start_ns[peer] = now;
      m_monitor->prev_grid_value[peer] = seen;
      return;
    }
    while (std::cmp_greater_equal(now - m_monitor->grid_start_ns[peer], m_window_ns)) {
      if (seen == m_monitor->prev_grid_value[peer]) {
        m_monitor->fp.fetch_add(1, std::memory_order_relaxed);
      }
      m_monitor->prev_grid_value[peer] = seen;
      m_monitor->grid_start_ns[peer] += static_cast<std::uint64_t>(m_window_ns);
    }
  }

  // --- the read plane ---

  /**
   * Runs the read plane, the uKharon paper's kernel-FD design verbatim. A node's heartbeat is a local store into its
   * own passive slot: zero network operations on the monitored side. The monitor pays one one-sided READ per monitored
   * peer per interval and applies the same-value-twice rule. The heartbeat and the READ are two crons, so a blocking
   * READ never freezes this node's own counter.
   */
  int run_read_plane() {
    const std::atomic_ref<std::uint64_t> my_counter(m_memory->buffer(passive_slot_of(m_my_index)).get<std::uint64_t>());
    m_instance.cron(m_config.heartbeat, m_heartbeat_policy, [state = m_state, my_counter] {
      state->my_heartbeat += 1;
      my_counter.store(state->my_heartbeat, std::memory_order_relaxed);
    });

    if (!m_probe) {
      start_read_detector_cron();
      return arm_end_and_run();
    }

    start_read_probe_cron();
    start_probe_timer(user_fp());
    m_instance.run();
    return 0;
  }

  /**
   * READs the heartbeat counter of `peer`. The remote slot is the one the peer stores its counter in, on its own node.
   * The local slot is the slot of the same index here, where `pulled` finds the value.
   * \throws `EnvironmentError` (`peer-unreachable`) when the READ fails.
   */
  void pull(std::uint32_t peer) {
    const std::size_t remote_slot = passive_slot_of(peer);
    const std::size_t local_slot = passive_slot_of(peer);
    m_memory->read(position_of(peer), remote_slot, local_slot, sizeof(std::uint64_t));
  }

  /** The counter the last READ of `peer` landed. */
  [[nodiscard]] std::uint64_t pulled(std::uint32_t peer) const {
    return std::atomic_ref<std::uint64_t>(m_memory->buffer(passive_slot_of(peer)).get<std::uint64_t>())
        .load(std::memory_order_relaxed);
  }

  /** Starts the detector's cron: the monitor READs on the timeout grid, and a failed READ (dead queue pair) is itself
   * the signal. */
  void start_read_detector_cron() {
    m_instance.cron(m_config.window, m_heartbeat_policy, [this] {
      if (m_state->alive[m_predecessor_index] == 0) {
        return;
      }
      const std::uint64_t now = steady_ns();
      bool dead_by_error = false;
      try {
        pull(m_predecessor_index);
      } catch (const std::exception &) {
        dead_by_error = true;
      }
      const std::uint64_t seen = pulled(m_predecessor_index);
      if (!dead_by_error) {
        if (seen == 0) {
          return;  // warm-up: the predecessor has not stored yet
        }
        if (seen != m_monitor->prev_read[m_predecessor_index]) {
          m_monitor->prev_read[m_predecessor_index] = seen;
          return;
        }
      }
      suspect(m_predecessor_index, now, now, 0, seen, dead_by_error);
    });
  }

  /**
   * Counts one value pulled from `peer`, by the rule the read plane's and the register plane's probes share. The same
   * value twice is one false positive. A change feeds the gap histogram. The value is then what the next pull is
   * compared with.
   */
  void count_pull(std::uint32_t peer, std::uint64_t seen) {
    if (seen == m_monitor->prev_read[peer]) {
      m_monitor->fp.fetch_add(1, std::memory_order_relaxed);
    } else {
      const std::uint64_t now = steady_ns();
      if (m_monitor->last_change_ns[peer] != 0) {
        m_monitor->gap_hist.add(now - m_monitor->last_change_ns[peer]);
      }
      m_monitor->last_change_ns[peer] = now;
    }
    m_monitor->prev_read[peer] = seen;
  }

  /** Starts the probe's cron: one READ per monitored peer on the window grid, each counted by the probes' rule. */
  void start_read_probe_cron() {
    m_instance.cron(m_config.window, async::Policy::HIGH_THROUGHPUT, [this] {
      for (const std::uint32_t peer : m_monitored) {
        pull(peer);
        const std::uint64_t seen = pulled(peer);
        if (seen == 0) {
          continue;  // warm-up: the peer has not stored yet
        }
        count_pull(peer, seen);
      }
    });
  }

  // --- the register plane ---

  /**
   * Runs the register plane, the paper's register detector (Table 4: "stores it in a register ... a local or a remote
   * register read").
   * - One word register per node under Plane::AUTO: the one-sided plane over RDMA with atomics, the message plane
   *   elsewhere.
   * - The heartbeat is a one-op batch writing the node's own register at its own rank: local on the message plane,
   *   the self pair on the one-sided plane.
   * - The monitor is a one-op batch reading the peer's register at that rank, with the same-value-twice rule.
   * - A tick whose batch is still open skips and counts.
   *
   * Every node creates the n registers in index order, so the one-sided word indices agree.
   */
  int run_register_plane() {
    m_registers.reserve(m_n);
    for (std::uint32_t index = 0; index < m_n; ++index) {
      m_registers.push_back(m_instance.create_register<std::uint64_t>("hb" + std::to_string(index)));
    }
    if (m_registers.front().replicas() != m_n) {
      std::cerr << "fd: the register plane needs every node to be a replica\n";
      return 1;
    }
    std::cout << m_name << ": register plane: "
              << (m_registers.front().plane() == registers::Plane::ONE_SIDED ? "one-sided" : "message")
              << " (Plane::AUTO)\n";

    m_pull_batches.resize(m_n);
    m_pull_open.assign(m_n, false);
    m_pulls.assign(m_n, fd::RegisterPull{});
    m_instance.cron(m_config.heartbeat, m_heartbeat_policy, [this] { emit_register_heartbeat(); });
    if (!m_probe) {
      start_register_detector_cron();
      return arm_end_and_run();
    }

    start_register_probe_cron();
    start_probe_timer(user_fp());
    m_instance.run();
    return 0;
  }

  /** The replica rank of the node at `index`: every node is a replica, in position order. */
  [[nodiscard]] std::size_t rank_of(std::uint32_t index) const { return m_positions[index].index(); }

  /** Logs a skipped tick at INFO, the first and every hundredth. The count is the loop thread's own: no other thread
   * reads it. */
  void note_skipped_tick() {
    if (m_skipped_ticks == 1 || m_skipped_ticks % SKIPPED_TICKS_EVERY == 0) {
      Logger::get().info(
          "fd: {} register tick(s) skipped with their batch still open (one batch in flight per register)",
          m_skipped_ticks);
    }
  }

  /** Sends the heartbeat: a one-op batch writing this node's register at its own rank. A tick with the batch still open
   * skips. */
  void emit_register_heartbeat() {
    if (!fd::tick_or_skip(m_heartbeat_open, m_skipped_ticks)) {
      note_skipped_tick();
      return;
    }

    m_state->my_heartbeat += 1;
    // The previous heartbeat's handle ends before the next batch opens (its claim on the register is its own).
    m_heartbeat_batch.reset();
    m_heartbeat_batch.emplace(m_registers[m_my_index].batch());
    m_heartbeat_batch->write(rank_of(m_my_index), m_state->my_heartbeat);
    m_heartbeat_open = true;
    m_heartbeat_batch->await_async(ONE_SUCCESS, [this](bool) { m_heartbeat_open = false; });
  }

  /** Reads `peer`'s register once, at the peer's own rank. `on_seen` gets the value, or nothing after a failed read. A
   * tick with that peer's batch still open skips. */
  void pull_register(std::uint32_t peer, std::function<void(std::optional<std::uint64_t>)> on_seen) {
    if (!fd::tick_or_skip(m_pull_open[peer], m_skipped_ticks)) {
      note_skipped_tick();
      return;
    }

    const std::size_t rank = rank_of(peer);
    std::optional<registers::Batch<std::uint64_t>> &pull = m_pull_batches[peer];
    pull.reset();  // the previous pull's handle ends before the next batch opens
    pull.emplace(m_registers[peer].batch());
    pull->read(rank);
    m_pull_open[peer] = true;
    pull->await_async(ONE_SUCCESS, [this, peer, rank, on_seen = std::move(on_seen)](bool completed) {
      m_pull_open[peer] = false;
      on_seen(completed && m_pull_batches[peer]->ok(rank)
                  ? std::optional<std::uint64_t>(m_pull_batches[peer]->value(rank))
                  : std::nullopt);
    });
  }

  /** Starts the detector's cron: the monitor reads its peers' registers on the window grid. The same value twice, or a
   * failed read, is the suspicion. */
  void start_register_detector_cron() {
    m_instance.cron(m_config.window, m_heartbeat_policy, [this] {
      for (const std::uint32_t peer : m_monitored) {
        if (m_state->alive[peer] == 0) {
          continue;
        }
        pull_register(peer, [this, peer](std::optional<std::uint64_t> seen) { on_detector_pull(peer, seen); });
      }
    });
  }

  /** Takes the result of the detector's read of `peer`: a zero is the warm-up, the same value twice or a failed read is
   * the suspicion. */
  void on_detector_pull(std::uint32_t peer, std::optional<std::uint64_t> seen) {
    if (seen.has_value() && *seen == 0) {
      return;  // warm-up: the peer has not written yet
    }
    if (m_pulls[peer].suspect(seen)) {
      const std::uint64_t now = steady_ns();
      suspect(peer, now, now, 0, seen.value_or(0), !seen.has_value());
    }
  }

  /** Starts the probe's cron: one read per monitored peer on the window grid, each counted by the probes' rule. */
  void start_register_probe_cron() {
    m_instance.cron(m_config.window, async::Policy::HIGH_THROUGHPUT, [this] {
      for (const std::uint32_t peer : m_monitored) {
        pull_register(peer, [this, peer](std::optional<std::uint64_t> seen) { on_probe_pull(peer, seen); });
      }
    });
  }

  /** Takes the result of the probe's read of `peer`: a failed read or a zero (the warm-up) counts nothing. */
  void on_probe_pull(std::uint32_t peer, std::optional<std::uint64_t> seen) {
    if (!seen.has_value() || *seen == 0) {
      return;
    }
    count_pull(peer, *seen);
  }

  Commpass &m_instance;
  backends::Backend &m_backend;

  /** The passive slots the write and read planes run over (the backend's remote memory), null on a backend without
   * them. */
  backends::RemoteMemory *m_memory;
  const Config &m_config;
  const fd::Variant &m_variant;
  const fd::Flags &m_flags;
  const bool m_ring;
  const bool m_probe;
  const std::uint32_t m_n;  ///< n, the number of nodes: the paper's symbol (\see ukharon::FdState)
  const std::string m_token;
  const system::IsolationLevel m_isolation;
  const std::string m_name;
  const std::uint32_t m_my_index;
  const std::uint32_t m_successor_index;
  const std::uint32_t m_predecessor_index;
  std::vector<std::uint32_t> m_monitored;  ///< the peers this node watches: the predecessor, or everyone else
  std::vector<net::Position> m_positions;  ///< every peer's position by list index, looked up once
  const std::uint32_t m_links;
  const std::string m_backend_name;
  std::shared_ptr<FdState> m_state;
  std::shared_ptr<Monitor> m_monitor;

  /** The wait of the heartbeat cron. The operational read and register detectors' window crons take it too. */
  const async::Policy m_heartbeat_policy;

  // The register plane's members, down to the count of skipped ticks.
  std::vector<registers::Register<std::uint64_t>> m_registers;  ///< one word register per node, "hb<index>"

  /** The heartbeat's batch of one operation, held until it completed. */
  std::optional<registers::Batch<std::uint64_t>> m_heartbeat_batch;
  bool m_heartbeat_open{false};
  std::vector<std::optional<registers::Batch<std::uint64_t>>> m_pull_batches;  ///< the monitor's one-op batch per peer
  std::vector<bool> m_pull_open;
  std::vector<fd::RegisterPull> m_pulls;  ///< the rule's memory per peer
  std::size_t m_skipped_ticks{0};         ///< ticks that found their batch still open

  const std::int64_t m_window_ns;                ///< every plane's window, as the arrival fields count time
  std::optional<async::TimerHandle> m_deadline;  ///< --detect lib-timeout
  std::shared_ptr<FdShared> m_shared;            ///< the xdp planes' state
};

/** Builds the options of the instance: the backend, the isolation from FD_ISOLATION, the probes' kernel cores, the
 * power level, the cores, the queues, the UDP group, the mcast plane's knob. */
Commpass::Options options_from_env(const Config &config, system::IsolationLevel isolation) {
  Commpass::Options options{.backend = config.backend, .system = {.isolation_level = isolation}};
  if (config.variant->flags.probe) {
    options.system.kernel_isolated_cores = ukharon::parse_kernel_cores_env();
  }

  // FD_POWER=auto|high|balanced|low: the loop's wait floor and, under high, the cores' power state.
  const char *power_env = std::getenv("FD_POWER");
  options.system.power_level = examples::args::parse_power(power_env != nullptr ? power_env : "");

  // FD_CORES=1,2-3: the instance's cores (empty: the choice by topology).
  const char *cores_env = std::getenv("FD_CORES");
  options.system.cores = examples::args::parse_list(cores_env != nullptr ? cores_env : "", "FD_CORES");

  // FD_QUEUES=n: the NIC RX queue steered to this process (empty: the backend's default).
  const char *queues_env = std::getenv("FD_QUEUES");
  options.system.queues = examples::args::parse_list(queues_env != nullptr ? queues_env : "", "FD_QUEUES");

  // COMMPASS_UDP_MULTICAST_GROUP gives the UDP backend a group to join.
  options.udp_multicast_group = examples::args::udp_multicast_group_from_env();
  if (config.variant->flags.plane == fd::Plane::MULTICAST) {
    // COMMPASS_RDMA_MULTICAST=off forces the RDMA unicast fan-out; anything else is AUTO.
    const char *multicast_env = std::getenv("COMMPASS_RDMA_MULTICAST");
    if (multicast_env != nullptr && std::string_view(multicast_env) == "off") {
      options.rdma_multicast = backends::RdmaMulticast::OFF;
    }
  }

  return options;
}

}  // namespace

/** Parses the command line, reads the environment, calls `init` and runs the detector. A bad command line prints its
 * reason and the usage. A library error out of the rest prints the `fatal:` line, and any other exception one
 * `fd: ...` line. All three exit with 1. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();  // the example backends, before the first init
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  Config config;
  try {
    config = parse(argc, argv);
  } catch (const std::exception &error) {
    std::cerr << error.what() << "\nusage: " << argv[0] << USAGE;
    return 1;
  }

  try {
    const char *isolation_env = std::getenv("FD_ISOLATION");
    const system::IsolationLevel isolation =
        examples::args::parse_isolation(isolation_env != nullptr ? isolation_env : "");
    Commpass instance = Commpass::init(config.iface, config.peers, options_from_env(config, isolation));
    Detector detector(instance, config, isolation);
    return detector.run();
  } catch (const commpass::Error &error) {
    return examples::fatal(error);
  } catch (const std::exception &error) {
    std::cerr << "fd: " << error.what() << '\n';
    return 1;
  }
}
