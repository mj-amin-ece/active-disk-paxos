#pragma once

#include "system/cpu/isolation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <sched.h>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/*
 * The failure detectors' core, in the programs' layer. The `ukharon` namespace holds the shared types and pure
 * helpers of the Ukharon-style ring and FiDe-style all-to-all detectors: the message, the clocks, the ring, the
 * freeze rule, the gap histogram. The `fd` namespace holds the variant table of the one program `fd`, which folds
 * the paper's twenty detector programs: the flags, the table, the record lines. It has no instance and no backend.
 * Used by `examples/fd.cpp`; pinned by `ukharon_test.cpp`, `fd_core_test.cpp` and `fd_register_test.cpp` under
 * `examples/protocols/tests/`.
 */

/** The detectors' shared logic: algos/fd/ukharon_kernel_fd.pseudo's types and rules. */
namespace ukharon {

/** The kinds of the FD channel's one message: a heartbeat, a failure notification, a clock probe and its echo. */
enum class MsgType : std::uint8_t {
  HEARTBEAT = 1,
  FAILURE = 2,
  PROBE = 3,        ///< clock-offset probe (Cristian), echoed by the peer
  PROBE_REPLY = 4,  ///< the echo, carrying the peer's CLOCK_REALTIME stamp
};

/** Nanoseconds per microsecond, for the histogram's bucket arithmetic. */
inline constexpr double NS_PER_US = 1e3;

// The two benchmark clocks. CLOCK_MONOTONIC (steady) serves the deltas a node takes on its own clock. CLOCK_REALTIME
// serves the correlation across nodes, to be corrected by the offsets the probes estimate (`probe_sample`). Both are
// read through the vDSO, at about 20 ns a call.

/** The steady clock now, in nanoseconds since its epoch. */
inline std::uint64_t steady_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

/** The system clock now, in nanoseconds since the epoch (NTP-bounded; what cross-node correlation uses). */
inline std::uint64_t real_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
          .count());
}

/**
 * One Cristian sample from a completed probe round trip, computed on the prober: offset = peer_clock - my_clock
 * (signed), |error| <= rtt/2. The rtt itself is a pure single-clock measurement (steady), so it doubles as the
 * per-backend RTT microbenchmark.
 */
struct ProbeSample {
  std::int64_t offset_ns;
  std::uint64_t rtt_ns;
};

/**
 * The FD channel's message. Field use by type:
 * - HEARTBEAT: `node_index` is the sender's ring index, `counter` the heartbeat sequence.
 * - FAILURE: `node_index` is the suspected ring index.
 * - PROBE: `node_index` is the prober's ring index, `t0_real` and `t0_steady` the prober's clocks.
 * - PROBE_REPLY: the same as PROBE, plus `t_peer_real`, the responder's CLOCK_REALTIME.
 *
 * One struct for everything. The routine table is keyed by tag, so a routine sees only frames of its own type, and
 * several structs per channel would work too. One is kept for the kernel-side variants, whose program is generated
 * for one packet layout.
 */
struct UkharonMessage {
  MsgType type;
  std::uint32_t node_index;
  std::uint64_t counter;
  std::uint64_t t0_real;
  std::uint64_t t0_steady;
  std::uint64_t t_peer_real;
};

/**
 * The Cristian sample of a PROBE_REPLY. `arrival_real` and `arrival_steady` are the prober's two clocks, read when the
 * reply arrives: the end of the round trip that `t0_real` and `t0_steady` started.
 */
inline ProbeSample probe_sample(const UkharonMessage &reply, std::uint64_t arrival_real,
                                std::uint64_t arrival_steady) noexcept {
  return {
      .offset_ns =
          static_cast<std::int64_t>(reply.t_peer_real) - static_cast<std::int64_t>((reply.t0_real + arrival_real) / 2),
      .rtt_ns = arrival_steady - reply.t0_steady,
  };
}

// The ring. Every node knows its `index` (0 .. n - 1) and the cluster size `n`. `n` is the number of nodes, the
// paper's symbol: the FD-CONFIG line prints it as `n=`. A node sends its heartbeats to its successor and monitors its
// predecessor. The ring is not re-linked when a node is suspected, and the pseudocode does not re-link it either: the
// node before a dead one is then monitored by nobody.

/** The ring successor of `index` in a ring of `n` nodes. */
inline std::uint32_t successor_of(std::uint32_t index, std::uint32_t n) noexcept {
  return (index + 1) % n;
}

/** The ring predecessor of `index` in a ring of `n` nodes. */
inline std::uint32_t predecessor_of(std::uint32_t index, std::uint32_t n) noexcept {
  return (index + n - 1) % n;
}

/**
 * Per-node failure-detector state. The two counter fields (the current view and the snapshot at the last check)
 * encode the Ukharon freeze rule. A predecessor that has not bumped its counter between two consecutive check ticks
 * is suspected. No field is atomic: the crons and the routines that touch them all run on the one loop thread.
 */
struct FdState {
  std::uint32_t index{0};  ///< our own index in the ring
  std::uint32_t n{0};      ///< the number of nodes, the paper's symbol

  std::uint64_t my_heartbeat{0};                    ///< our outgoing counter
  std::uint64_t predecessor_heartbeat{0};           ///< last value we received from predecessor
  std::uint64_t predecessor_heartbeat_previous{0};  ///< snapshot at the previous check tick

  // Benchmark instrumentation: when the predecessor's heartbeat was last received, on both clocks. Steady serves
  // single-clock deltas on this node, realtime the NTP-bounded cross-node correlation.
  std::uint64_t last_heartbeat_steady_ns{0};
  std::uint64_t last_heartbeat_real_ns{0};

  std::vector<std::uint8_t> alive;  ///< 1 = alive, 0 = suspected
};

/** A fresh FdState for node `index` in a ring of size `n`: every node alive. */
inline FdState make_state(std::uint32_t index, std::uint32_t n) {
  FdState state;
  state.index = index;
  state.n = n;
  state.alive.assign(n, 1);
  return state;
}

/**
 * Applies the Ukharon freeze rule, kept apart so a test can call it. The check cron must tick at an interval longer
 * than the heartbeat's, so that a live predecessor advances its counter at least once between two checks. A check
 * interval at or below the heartbeat's suspects a live predecessor. A counter that advanced becomes the new snapshot.
 * \return true when the predecessor is suspected: its counter did not advance since the previous check
 */
inline bool predecessor_frozen(FdState &state) noexcept {
  if (state.predecessor_heartbeat == state.predecessor_heartbeat_previous) {
    return true;
  }
  state.predecessor_heartbeat_previous = state.predecessor_heartbeat;
  return false;
}

/**
 * Parses FD_KERNEL_CORES=ignore|prefer|require into `Options::system.kernel_isolated_cores`: whether to adopt the
 * cores the boot isolated with isolcpus. Unset or empty is ignore. Throws `std::runtime_error` on another word.
 * \see system::KernelIsolatedCores
 */
inline commpass::system::KernelIsolatedCores parse_kernel_cores_env() {
  const char *env = std::getenv("FD_KERNEL_CORES");
  const std::string_view value = (env != nullptr) ? env : "";
  if (value.empty() || value == "ignore") {
    return commpass::system::KernelIsolatedCores::IGNORE;
  }
  if (value == "prefer") {
    return commpass::system::KernelIsolatedCores::PREFER;
  }
  if (value == "require") {
    return commpass::system::KernelIsolatedCores::REQUIRE;
  }
  throw std::runtime_error("FD_KERNEL_CORES must be ignore|prefer|require");
}

/**
 * Raises the calling thread one priority level above the one it inherited, up to the policy's highest. Under a
 * SCHED_FIFO harness (`rt_prio` in the probes' play) the busy-wait crons never yield, and FIFO does not preempt a
 * thread of equal priority. A service thread on their cores would then never run: a probe would print no summary.
 * The run timer calls this first, so its rare wakeups preempt the spinners. It does nothing under a policy other than
 * SCHED_FIFO and SCHED_RR.
 */
inline void boost_service_thread_priority() noexcept {
  const int policy = sched_getscheduler(0);
  if (policy != SCHED_FIFO && policy != SCHED_RR) {
    return;
  }
  sched_param params{};
  if (sched_getparam(0, &params) != 0) {
    return;
  }
  params.sched_priority = std::min(sched_get_priority_max(policy), params.sched_priority + 1);
  (void) sched_setscheduler(0, policy, &params);
}

/**
 * A log-spaced histogram of the gaps between heartbeats, the raw material for the curve of false-positive rate against
 * timeout. One run that records every gap gives the rate at every timeout: a gap G counts as `floor(G/T)` expired
 * windows at timeout T. A run per timeout gives one noisy point each. There are 20 buckets per decade over
 * 10 us .. 10 s, a bucket width of +/-6%. The counters are atomic, so the hot path (a routine or a cron) and the dump
 * at the end of the run never race.
 */
struct GapHistogram {
  static constexpr int BUCKETS_PER_DECADE = 20;
  static constexpr double MIN_US = 10.0;  ///< the lower edge of the first bucket
  static constexpr int DECADES = 6;       ///< 10 us .. 10 s
  static constexpr int BUCKET_COUNT = BUCKETS_PER_DECADE * DECADES;

  std::array<std::atomic<std::uint64_t>, BUCKET_COUNT> buckets{};
  std::atomic<std::uint64_t> under{0};  ///< gaps below MIN_US
  std::atomic<std::uint64_t> over{0};   ///< gaps beyond the last bucket

  /** Adds one gap to its bucket (or to `under` / `over`). */
  void add(std::uint64_t gap_ns) noexcept {
    const double gap_us = static_cast<double>(gap_ns) / NS_PER_US;
    if (gap_us < MIN_US) {
      under.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const int bucket = static_cast<int>(static_cast<double>(BUCKETS_PER_DECADE) * std::log10(gap_us / MIN_US));
    if (bucket >= BUCKET_COUNT) {
      over.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    buckets[static_cast<std::size_t>(bucket)].fetch_add(1, std::memory_order_relaxed);
  }

  /** The FD-GAP-HIST line: sparse "index:count" pairs. The midpoint of bucket i, in microseconds, is
   * `MIN_US * 10^((i + 0.5) / BUCKETS_PER_DECADE)`. */
  [[nodiscard]] std::string dump_line(const char *variant, std::uint32_t links, unsigned long observed_s) const {
    std::ostringstream out;
    out << "FD-GAP-HIST variant=" << variant << " links=" << links << " obs_s=" << observed_s << " min_us=" << MIN_US
        << " bpd=" << BUCKETS_PER_DECADE << " under=" << under.load() << " over=" << over.load() << " data=";

    bool first = true;
    for (int bucket = 0; bucket < BUCKET_COUNT; ++bucket) {
      const auto count = buckets[static_cast<std::size_t>(bucket)].load();
      if (count == 0) {
        continue;
      }
      if (!first) {
        out << ',';
      }
      out << bucket << ':' << count;
      first = false;
    }
    return out.str();
  }
};

/**
 * Marks node `failed` as suspected. An index outside the ring is ignored. Marking twice changes nothing, so a FAILURE
 * notice that arrives again does no harm.
 */
inline void mark_failed(FdState &state, std::uint32_t failed) noexcept {
  if (failed < state.n) {
    state.alive[failed] = 0;
  }
}

}  // namespace ukharon

/**
 * The variant table of `fd`. Five axes span the paper's twenty detector programs: topology, heartbeat plane, detection
 * rule, mode (operational or false-positive probe) and sender model. Two more complete a set: the FAILURE notification
 * kind, and one all-to-all probe whose heartbeat leaves as a multicast while its reception runs in the kernel. Every
 * program of the paper is one distinct flag set. Its record shapes are the table's data, so the fold reproduces them
 * exactly: the `variant=` token, and which optional fields FD-CONFIG, FD-SUSPECT and FD-FP-SUMMARY carry
 * (docs/internal/reference/records.md).
 */
namespace fd {

/** Who monitors whom: a ring, or all-to-all. */
enum class Topology : std::uint8_t { RING, ALL };

/** How the heartbeat travels. The comment on the flags at the top of `fd.cpp` describes each plane. */
enum class Plane : std::uint8_t {
  SEND,
  MULTICAST,
  WRITE,
  READ,
  XDP,
  XDP_TIMER,
  REGISTER  ///< One word register per node: the heartbeat a local write, the monitor a remote read.
};

/** The rule that turns silence into a suspicion. */
enum class Detect : std::uint8_t { FREEZE, DEADLINE, READ_TWICE, LIB_TIMEOUT, KERNEL_TIMER };

/**
 * How the heartbeats are emitted.
 * - SINGLE: the heartbeat cron alone.
 * - THREADS: the threaded sender of the uKharon paper, as the heartbeat cron plus a Cristian clock-probe cron and its
 *   echo. They are separate timers and routines of the one loop thread, so no mutex serialises their sends.
 */
enum class Sender : std::uint8_t { SINGLE, THREADS };

/** How the FAILURE notice leaves: one send to each other node but the suspect, or one multicast. */
enum class Notify : std::uint8_t { UNICAST, MULTICAST };

/** Which optional fields FD-SUSPECT carries: FIDE (none), STANDARD (pred_hb), THREADS (last_hb_real_ns and pred_hb),
 * PULL (pred_hb and read_error=1 on a failed READ). */
enum class SuspectShape : std::uint8_t { FIDE, STANDARD, THREADS, PULL };

/** One flag set: the axes of one detector program. */
struct Flags {
  Topology topology{Topology::RING};
  Plane plane{Plane::SEND};
  Detect detect{Detect::FREEZE};
  bool probe{false};
  Sender sender{Sender::SINGLE};
  Notify notify{Notify::UNICAST};        ///< operational only; probes never notify
  bool heartbeat_send_multicast{false};  ///< xdp plane: the heartbeat leaves as one multicast (fide_pure_fp)
  bool operator==(const Flags &) const = default;
};

/** One row of the table: the program's name, its token, its flags and the shapes of its records. */
struct Variant {
  std::string_view program;  ///< the paper's program this flag set reproduces (the register rows: a name of their own)
  std::string_view token;    ///< the `variant=` value its records carry
  Flags flags;
  bool links_in_config;          ///< FD-CONFIG carries links= (three all-to-all probes)
  bool links_in_summary;         ///< FD-FP-SUMMARY carries links= (every all-to-all probe)
  std::string_view window_name;  ///< the window's name in the probes' records: "check" or "timeout"
  SuspectShape suspect;
};

/**
 * The paper's twenty programs as flag sets, with the record shapes each printed, and the four register-plane rows. A
 * row names its three axes and the flags it sets. A field of `Flags` it leaves out keeps the default of the struct.
 */
inline constexpr std::array<Variant, 24> VARIANTS{{
    {.program = "ukharon",
     .token = "poll",
     .flags = {.topology = Topology::RING, .plane = Plane::SEND, .detect = Detect::FREEZE, .sender = Sender::THREADS},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::THREADS},
    {.program = "ukharon_timeout",
     .token = "timeout",
     .flags =
         {.topology = Topology::RING, .plane = Plane::SEND, .detect = Detect::LIB_TIMEOUT, .sender = Sender::THREADS},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::THREADS},
    {.program = "ukharon_st",
     .token = "st",
     .flags = {.topology = Topology::RING, .plane = Plane::SEND, .detect = Detect::DEADLINE},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide",
     .token = "fide",
     .flags = {.topology = Topology::ALL, .plane = Plane::SEND, .detect = Detect::DEADLINE},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::FIDE},
    {.program = "ukharon_passive",
     .token = "passive",
     .flags =
         {.topology = Topology::RING, .plane = Plane::WRITE, .detect = Detect::DEADLINE, .notify = Notify::MULTICAST},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_passive",
     .token = "fide_passive",
     .flags =
         {.topology = Topology::ALL, .plane = Plane::WRITE, .detect = Detect::DEADLINE, .notify = Notify::MULTICAST},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_pull",
     .token = "pull",
     .flags =
         {.topology = Topology::RING, .plane = Plane::READ, .detect = Detect::READ_TWICE, .notify = Notify::MULTICAST},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::PULL},
    {.program = "ukharon_pure",
     .token = "pure",
     .flags = {.topology = Topology::RING, .plane = Plane::XDP, .detect = Detect::DEADLINE},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_fp",
     .token = "fp_poll",
     .flags = {.topology = Topology::RING, .plane = Plane::SEND, .detect = Detect::FREEZE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_fp_timeout",
     .token = "fp_timeout",
     .flags = {.topology = Topology::RING, .plane = Plane::SEND, .detect = Detect::DEADLINE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "timeout",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_mcast_fp",
     .token = "ukharon_mcast_fp",
     .flags = {.topology = Topology::RING, .plane = Plane::MULTICAST, .detect = Detect::DEADLINE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "timeout",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_passive_fp",
     .token = "fp_passive",
     .flags = {.topology = Topology::RING, .plane = Plane::WRITE, .detect = Detect::FREEZE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_pull_fp",
     .token = "fp_pull",
     .flags = {.topology = Topology::RING, .plane = Plane::READ, .detect = Detect::READ_TWICE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_pure_fp",
     .token = "fp_pure",
     .flags = {.topology = Topology::RING, .plane = Plane::XDP, .detect = Detect::FREEZE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "ukharon_tpure_fp",
     .token = "fp_tpure",
     .flags = {.topology = Topology::RING, .plane = Plane::XDP_TIMER, .detect = Detect::KERNEL_TIMER, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_fp_timeout",
     .token = "fide_fp_timeout",
     .flags = {.topology = Topology::ALL, .plane = Plane::SEND, .detect = Detect::DEADLINE, .probe = true},
     .links_in_config = true,
     .links_in_summary = true,
     .window_name = "timeout",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_mcast_fp",
     .token = "fide_mcast_fp",
     .flags = {.topology = Topology::ALL, .plane = Plane::MULTICAST, .detect = Detect::DEADLINE, .probe = true},
     .links_in_config = true,
     .links_in_summary = true,
     .window_name = "timeout",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_passive_fp",
     .token = "fp_fide_passive",
     .flags = {.topology = Topology::ALL, .plane = Plane::WRITE, .detect = Detect::FREEZE, .probe = true},
     .links_in_config = false,
     .links_in_summary = true,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_pull_fp",
     .token = "fp_fide_pull",
     .flags = {.topology = Topology::ALL, .plane = Plane::READ, .detect = Detect::READ_TWICE, .probe = true},
     .links_in_config = false,
     .links_in_summary = true,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_pure_fp",
     .token = "fp_fide_pure",
     .flags = {.topology = Topology::ALL,
               .plane = Plane::XDP,
               .detect = Detect::FREEZE,
               .probe = true,
               .heartbeat_send_multicast = true},
     .links_in_config = true,
     .links_in_summary = true,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    // The register plane (the paper's "stores it in a register ... a local or a remote register read"). These rows
    // are no program of the paper, and their names are this plane's own.
    {.program = "ukharon_reg",
     .token = "reg",
     .flags = {.topology = Topology::RING,
               .plane = Plane::REGISTER,
               .detect = Detect::READ_TWICE,
               .notify = Notify::MULTICAST},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::PULL},
    {.program = "ukharon_reg_fp",
     .token = "fp_reg",
     .flags = {.topology = Topology::RING, .plane = Plane::REGISTER, .detect = Detect::READ_TWICE, .probe = true},
     .links_in_config = false,
     .links_in_summary = false,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
    {.program = "fide_reg",
     .token = "fide_reg",
     .flags = {.topology = Topology::ALL,
               .plane = Plane::REGISTER,
               .detect = Detect::READ_TWICE,
               .notify = Notify::MULTICAST},
     .links_in_config = false,
     .links_in_summary = true,
     .window_name = "check",
     .suspect = SuspectShape::PULL},
    {.program = "fide_reg_fp",
     .token = "fp_fide_reg",
     .flags = {.topology = Topology::ALL, .plane = Plane::REGISTER, .detect = Detect::READ_TWICE, .probe = true},
     .links_in_config = false,
     .links_in_summary = true,
     .window_name = "check",
     .suspect = SuspectShape::STANDARD},
}};

/** The row with this flag set, or nullptr when no row has it. */
inline const Variant *lookup(const Flags &flags) noexcept {
  for (const auto &variant : VARIANTS) {
    if (variant.flags == flags) {
      return &variant;
    }
  }
  return nullptr;
}

/** The row by program name, or nullptr. */
inline const Variant *lookup_program(std::string_view program) noexcept {
  for (const auto &variant : VARIANTS) {
    if (variant.program == program) {
      return &variant;
    }
  }
  return nullptr;
}

/**
 * The pull rule of the register plane: the read plane's rule over a register read. Nothing read (a failed read) is a
 * suspicion, the same value twice is one, a new value is life and is remembered.
 */
struct RegisterPull {
  std::uint64_t last{0};

  /**
   * Applies the rule to what one tick read, and remembers a new value.
   * \return true when `seen` is a suspicion of the peer: no value, or the value of the previous tick
   */
  bool suspect(std::optional<std::uint64_t> seen) noexcept {
    if (!seen.has_value() || *seen == last) {
      return true;
    }
    last = *seen;
    return false;
  }
};

/**
 * A plane's tick guard: a tick whose batch is still open skips and is counted in `skipped`. A second batch on the
 * same register throws `LogicError` (`register-use`), and the exception would end the detector from inside its cron.
 * \return true when the tick may issue its batch
 */
inline bool tick_or_skip(bool batch_open, std::size_t &skipped) noexcept {
  if (batch_open) {
    ++skipped;
    return false;
  }
  return true;
}

/** The flag word of a topology. */
constexpr std::string_view name_of(Topology topology) noexcept {
  return topology == Topology::RING ? "ring" : "all";
}

/** The flag word of a plane. */
constexpr std::string_view name_of(Plane plane) noexcept {
  switch (plane) {
    case Plane::SEND: return "send";
    case Plane::MULTICAST: return "mcast";
    case Plane::WRITE: return "write";
    case Plane::READ: return "read";
    case Plane::XDP: return "xdp";
    case Plane::XDP_TIMER: return "xdp-timer";
    case Plane::REGISTER: return "register";
  }
  return "send";
}

/** The flag word of a detection rule. */
constexpr std::string_view name_of(Detect detect) noexcept {
  switch (detect) {
    case Detect::FREEZE: return "freeze";
    case Detect::DEADLINE: return "deadline";
    case Detect::READ_TWICE: return "read-twice";
    case Detect::LIB_TIMEOUT: return "lib-timeout";
    case Detect::KERNEL_TIMER: return "kernel-timer";
  }
  return "freeze";
}

/** The FAILURE notification a row uses when none is asked for: the write, read and register planes multicast, the
 * others unicast. A probe never notifies and gets unicast. */
constexpr Notify derived_notify(const Flags &flags) noexcept {
  return (!flags.probe && (flags.plane == Plane::WRITE || flags.plane == Plane::READ || flags.plane == Plane::REGISTER))
      ? Notify::MULTICAST
      : Notify::UNICAST;
}

/** The canonical flag words of a set (defaults omitted), the form `variants_help` prints for every row. */
inline std::string flag_string(const Flags &flags) {
  std::string out = "--topology " + std::string(name_of(flags.topology)) + " --plane "
      + std::string(name_of(flags.plane)) + " --detect " + std::string(name_of(flags.detect));
  if (flags.probe) {
    out += " --probe";
  }
  if (flags.sender == Sender::THREADS) {
    out += " --sender threads";
  }
  if (!flags.probe && flags.notify != derived_notify(flags)) {
    out += (flags.notify == Notify::MULTICAST ? " --notify mcast" : " --notify unicast");
  }
  if (flags.heartbeat_send_multicast) {
    out += " --hb-send mcast";
  }
  return out;
}

/** The flags' grammar, for the message that refuses a flag word. */
inline constexpr std::string_view GRAMMAR =
    "--topology {ring,all} --plane {send,mcast,write,read,xdp,xdp-timer,register} --detect {freeze,deadline,read-twice,lib-timeout,kernel-timer}"
    " [--probe] [--sender {single,threads}] [--notify {unicast,mcast}] [--hb-send {unicast,mcast}]";

/** Every row of the table as a `program: flags` line, for the messages that refuse a flag word or a flag set. */
inline std::string variants_help() {
  std::string out;
  for (const auto &variant : VARIANTS) {
    out += "  " + std::string(variant.program) + ": " + flag_string(variant.flags) + "\n";
  }
  return out;
}

namespace detail {

/** The value words of each flag: a value's enumerator, or nothing for a word the flag does not take. */
inline std::optional<Topology> topology_of(std::string_view value) noexcept {
  if (value == "ring") {
    return Topology::RING;
  }
  if (value == "all") {
    return Topology::ALL;
  }
  return std::nullopt;
}

inline std::optional<Plane> plane_of(std::string_view value) noexcept {
  for (const Plane plane :
       {Plane::SEND, Plane::MULTICAST, Plane::WRITE, Plane::READ, Plane::XDP, Plane::XDP_TIMER, Plane::REGISTER}) {
    if (value == name_of(plane)) {
      return plane;
    }
  }
  return std::nullopt;
}

inline std::optional<Detect> detect_of(std::string_view value) noexcept {
  for (const Detect detect :
       {Detect::FREEZE, Detect::DEADLINE, Detect::READ_TWICE, Detect::LIB_TIMEOUT, Detect::KERNEL_TIMER}) {
    if (value == name_of(detect)) {
      return detect;
    }
  }
  return std::nullopt;
}

inline std::optional<Sender> sender_of(std::string_view value) noexcept {
  if (value == "single") {
    return Sender::SINGLE;
  }
  if (value == "threads") {
    return Sender::THREADS;
  }
  return std::nullopt;
}

inline std::optional<Notify> notify_of(std::string_view value) noexcept {
  if (value == "unicast") {
    return Notify::UNICAST;
  }
  if (value == "mcast") {
    return Notify::MULTICAST;
  }
  return std::nullopt;
}

/** Refuses a flag word: throws `std::invalid_argument` with the reason, the grammar and every row of the table. */
[[noreturn]] inline void fail(const std::string &why) {
  throw std::invalid_argument(why + "\nflags: " + std::string(GRAMMAR) + "\nthe flag sets:\n" + variants_help());
}

/** Which flags a parse has seen: the three required ones and --notify. */
struct Seen {
  bool topology{false};
  bool plane{false};
  bool detect{false};
  bool notify{false};
};

/**
 * Applies one `--word value` pair to `flags`, and notes in `seen` a flag the parse keeps track of. Throws
 * `std::invalid_argument` (through `fail`) on a word the grammar does not have or a value its flag does not take.
 */
inline void apply_flag(std::string_view word, std::string_view value, Flags &flags, Seen &seen) {
  if (word == "--topology") {
    const auto topology = topology_of(value);
    if (!topology) {
      fail("--topology must be ring|all, got: " + std::string(value));
    }
    flags.topology = *topology;
    seen.topology = true;

  } else if (word == "--plane") {
    const auto plane = plane_of(value);
    if (!plane) {
      fail("--plane must be send|mcast|write|read|xdp|xdp-timer|register, got: " + std::string(value));
    }
    flags.plane = *plane;
    seen.plane = true;

  } else if (word == "--detect") {
    const auto detect = detect_of(value);
    if (!detect) {
      fail("--detect must be freeze|deadline|read-twice|lib-timeout|kernel-timer, got: " + std::string(value));
    }
    flags.detect = *detect;
    seen.detect = true;

  } else if (word == "--sender") {
    const auto sender = sender_of(value);
    if (!sender) {
      fail("--sender must be single|threads, got: " + std::string(value));
    }
    flags.sender = *sender;

  } else if (word == "--notify") {
    const auto notify = notify_of(value);
    if (!notify) {
      fail("--notify must be unicast|mcast, got: " + std::string(value));
    }
    flags.notify = *notify;
    seen.notify = true;

  } else if (word == "--hb-send") {
    if (value != "unicast" && value != "mcast") {
      fail("--hb-send must be unicast|mcast, got: " + std::string(value));
    }
    flags.heartbeat_send_multicast = value == "mcast";

  } else {
    fail("unknown option: " + std::string(word));
  }
}

}  // namespace detail

/**
 * Parses the leading flag words. `first_positional` receives the index of the first word that is not an option. The
 * flags --topology, --plane and --detect are required. A missing --notify is derived (`derived_notify`), and probes
 * never notify. Throws `std::invalid_argument` with the grammar on a bad or missing word.
 */
inline Flags parse_flags(std::span<char *const> words, std::size_t &first_positional) {
  Flags flags;
  detail::Seen seen;
  first_positional = 0;
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::string_view word = words[i];
    if (!word.starts_with("--")) {
      break;
    }

    // --probe is the one flag that takes no value.
    if (word == "--probe") {
      flags.probe = true;
      ++first_positional;
      continue;
    }

    if (i + 1 >= words.size()) {
      detail::fail(std::string(word) + " needs a value");
    }
    detail::apply_flag(word, words[i + 1], flags, seen);
    ++i;
    first_positional += 2;
  }

  if (!seen.topology || !seen.plane || !seen.detect) {
    detail::fail("--topology, --plane and --detect are required");
  }
  if (!seen.notify || flags.probe) {
    flags.notify = derived_notify(flags);
  }
  return flags;
}

// --- the record lines, shaped by the variant ---
// docs/internal/reference/records.md describes every line and its fields.

/** The FD-CONFIG line's fields. */
struct ConfigFields {
  std::string_view node;
  std::uint32_t index;
  std::uint32_t n;  ///< the number of nodes, the paper's symbol: printed as `n=`

  /** The two interval words as given on the command line: the heartbeat's, then the window's. The paper's programs
   * printed them so. */
  std::string_view heartbeat_argument;
  std::string_view window_argument;

  std::uint32_t links;
  std::string_view isolation;
  std::string_view backend;
  std::uint64_t t_real_ns;
  std::uint64_t t_steady_ns;
};

/** The FD-CONFIG line: a probe's shape (microsecond intervals, `links=` for three all-to-all probes) or an operational
 * one's. */
inline std::string config_line(const Variant &variant, const ConfigFields &fields) {
  std::ostringstream out;
  out << "FD-CONFIG node=" << fields.node << " index=" << fields.index << " n=" << fields.n
      << " variant=" << variant.token;

  if (variant.flags.probe) {
    out << " hb_us=" << fields.heartbeat_argument << ' ' << variant.window_name << "_us=" << fields.window_argument;
    if (variant.links_in_config) {
      out << " links=" << fields.links;
    }
    out << " isolation=" << fields.isolation << " backend=" << fields.backend << " t_steady_ns=" << fields.t_steady_ns;
  } else {
    // every operational variant labels its second interval check_ms, the deadline ones too
    out << " hb_ms=" << fields.heartbeat_argument << " check_ms=" << fields.window_argument
        << " isolation=" << fields.isolation << " backend=" << fields.backend << " t_real_ns=" << fields.t_real_ns
        << " t_steady_ns=" << fields.t_steady_ns;
  }
  return out.str();
}

/** The FD-SUSPECT line's fields. */
struct SuspectFields {
  std::uint32_t predecessor;
  std::string_view name;
  std::uint64_t t_real_ns;
  std::uint64_t t_steady_ns;
  std::uint64_t last_heartbeat_real_ns;
  std::uint64_t last_heartbeat_steady_ns;
  std::uint64_t predecessor_heartbeat;
  bool read_error;
};

/** The FD-SUSPECT line, with the optional fields the variant's shape carries. */
inline std::string suspect_line(const Variant &variant, const SuspectFields &fields) {
  std::ostringstream out;
  out << "FD-SUSPECT pred=" << fields.predecessor << " name=" << fields.name << " t_real_ns=" << fields.t_real_ns
      << " t_steady_ns=" << fields.t_steady_ns;
  if (variant.suspect == SuspectShape::THREADS) {
    out << " last_hb_real_ns=" << fields.last_heartbeat_real_ns;
  }
  out << " last_hb_steady_ns=" << fields.last_heartbeat_steady_ns;
  if (variant.suspect != SuspectShape::FIDE) {
    out << " pred_hb=" << fields.predecessor_heartbeat;
  }
  if (variant.suspect == SuspectShape::PULL && fields.read_error) {
    out << " read_error=1";
  }
  return out.str();
}

/** The FD-FP-SUMMARY line's fields. */
struct SummaryFields {
  std::string_view heartbeat_argument;
  std::string_view window_argument;
  std::uint32_t links;
  std::uint64_t fp;
  unsigned long elapsed_s;
  double fp_per_min;
};

/** The FD-FP-SUMMARY line (`links=` for every all-to-all probe). */
inline std::string fp_summary_line(const Variant &variant, const SummaryFields &fields) {
  std::ostringstream out;
  out << "FD-FP-SUMMARY variant=" << variant.token << " hb_us=" << fields.heartbeat_argument << ' '
      << variant.window_name << "_us=" << fields.window_argument;
  if (variant.links_in_summary) {
    out << " links=" << fields.links;
  }
  out << " fp=" << fields.fp << " elapsed_s=" << fields.elapsed_s << " fp_per_min=" << fields.fp_per_min;
  return out.str();
}

/** The FD-DEATH-PLANNED line: the victim's planned kill time on both clocks. */
inline std::string death_planned_line(std::uint64_t t_real_ns, std::uint64_t t_steady_ns) {
  std::ostringstream out;
  out << "FD-DEATH-PLANNED t_real_ns=" << t_real_ns << " t_steady_ns=" << t_steady_ns;
  return out.str();
}

/** The FD-FAILURE-RECEIVE line: a FAILURE notice received, with the suspect and the sender. */
inline std::string failure_receive_line(std::uint32_t index, std::string_view name, std::string_view from,
                                        std::uint64_t t_real_ns, std::uint64_t t_steady_ns) {
  std::ostringstream out;
  out << "FD-FAILURE-RECV idx=" << index << " name=" << name << " from=" << from << " t_real_ns=" << t_real_ns
      << " t_steady_ns=" << t_steady_ns;
  return out.str();
}

/** The FD-PROBE line: one Cristian sample against a peer. */
inline std::string probe_line(std::string_view peer, std::int64_t offset_ns, std::uint64_t rtt_ns) {
  std::ostringstream out;
  out << "FD-PROBE peer=" << peer << " offset_ns=" << offset_ns << " rtt_ns=" << rtt_ns;
  return out.str();
}

/** The FD-FP-COUNT line: a probe's running count. */
inline std::string fp_count_line(std::uint64_t false_positives, unsigned long elapsed_s) {
  std::ostringstream out;
  out << "FD-FP-COUNT fp=" << false_positives << " elapsed_s=" << elapsed_s;
  return out.str();
}

}  // namespace fd
