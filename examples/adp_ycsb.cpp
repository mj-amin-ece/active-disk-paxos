#include "active_disk_paxos_core.h"
#include "args.h"
#include "backends/backend.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "latency_dump.h"
#include "runtime/registers/message.h"
#include "system/role.h"
#include "utils/constants.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

/*
 * adp_ycsb: the closed-loop, YCSB-style benchmark of the Active Disk Paxos register (`active_disk_paxos_core.h`).
 * Member processes host a replica of every register and serve. Client processes keep `<outstanding>` operations in
 * flight, each on a register of its own, and issue the next one when one completes. The mix is `<get_pct>` reads and
 * the rest writes of random values, over keys drawn uniformly or Zipfian (theta 0.99). Each client records every
 * operation's kind and latency in <dump_dir>/<node>.csv and prints one `ADP-RESULT` line. It then keeps its load on
 * until the harness reaps it, so a client that finishes first does not leave the others' windows unloaded.
 *
 * Run: `adp_ycsb <iface> <udp|afxdp|rdma|auto> <member|client> <port> <get_pct 0-100> <registers> <zipf|uniform>
 * <ranked|fast> <outstanding> <ops> <warmup> <payload 8|16|64|256|488> <dump_dir> name=ip[:port] ...`.
 *
 * `<reads>` picks the read. `ranked` is the paper's: an rr-read, then the write-back. `fast` tries a one-round survey
 * of a majority first, and falls back to the ranked read when the majority disagrees.
 *
 * The backend is one word, so one binary runs on UDP, AF_XDP and RDMA. The register is on the message plane on all
 * three: its slot holds two ranks, a tag and the value, which no 8-byte one-sided word can carry.
 */

namespace {

/** The positional words. */
enum Word : int {
  IFACE = 1,
  BACKEND = 2,
  ROLE = 3,
  PORT = 4,
  GET_PERCENT = 5,
  REGISTERS = 6,
  DIST = 7,
  READS = 8,
  OUTSTANDING = 9,
  OPS = 10,
  WARMUP = 11,
  PAYLOAD = 12,
  DUMP_DIR = 13,
  PEERS = 14
};

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <member|client> <port> <get_pct 0-100> <registers> <zipf|uniform> <ranked|fast>"
    " <outstanding> <ops> <warmup> <payload 8|16|64|256|488> <dump_dir> name=ip[:port] [name=ip[:port] ...]\n";

/** The largest port. */
constexpr std::uint64_t MAX_PORT = 65535;

/** A percentage's bound; the coin draws 0..99. */
constexpr int PERCENT = 100;

/** YCSB's default skew. */
constexpr double ZIPF_THETA = 0.99;

/** The per-process seed's base ("ADPX"); the peer-list position is added. */
constexpr std::uint64_t SEED_BASE = 0x41445058ULL;

/** The most operations one process keeps in flight: the engine opens at most 64 batches at once. */
constexpr std::uint64_t MAX_OUTSTANDING = 64;

/** The most registers: their names must hash to distinct 16-bit ids, which stays cheap well below 65536. */
constexpr std::uint64_t MAX_REGISTERS = 4096;

/** How many random draws look for an idle register before the scan takes the next idle one. */
constexpr int KEY_DRAWS = 32;

/**
 * The shortest warm-up, whatever `<warmup>` says. It is longer than the skew of the clients' starts, so every client
 * is loading before any client's window opens. The clients start together after the discovery round, but a play
 * launches them over SSH, host by host.
 */
constexpr auto WARMUP_FLOOR = std::chrono::seconds(3);

/** The longest wait of one loop step while operations are in flight. */
constexpr auto STEP_WAIT = std::chrono::milliseconds(1);

/** Milliseconds per second: the record gives the window's length in milliseconds. */
constexpr double MS_PER_SECOND = 1000.0;

/** The decimals of the per-operation ratios of the record line. */
constexpr int RATIO_DIGITS = 3;

/** The largest payload: a compare-and-swap carries two 512-byte slots' worth, and the slot's header is 24 bytes. */
constexpr std::size_t PAYLOAD_CEILING = 488;

/**
 * Parses the membership role, which the library needs before discovery. Throws `examples::args::Usage` on another
 * word.
 */
commpass::system::Role parse_role(std::string_view word) {
  if (word == "member") {
    return commpass::system::Role::MEMBER;
  }
  if (word == "client") {
    return commpass::system::Role::CLIENT;
  }
  throw examples::args::Usage("role must be member|client");
}

/**
 * The standard YCSB Zipfian sampler (Gray et al., "Quickly generating billion-record synthetic databases"): draws a
 * rank in [0, rank_count) where rank 0 is the hottest key, with skew theta. No scrambling: register i is rank i on
 * every node, so all clients share the hot registers.
 */
class Zipfian {
 public:
  /** A sampler over `rank_count` ranks with skew `theta`: the constants of Gray's inversion, computed once. */
  Zipfian(std::size_t rank_count, double theta) : m_rank_count(rank_count), m_theta(theta) {
    for (std::size_t rank = 1; rank <= rank_count; ++rank) {
      m_zetan += 1.0 / std::pow(static_cast<double>(rank), theta);
    }
    m_alpha = 1.0 / (1.0 - theta);
    const double zeta2 = 1.0 + second_rank_weight(theta);
    m_eta = (1.0 - std::pow(2 / static_cast<double>(rank_count), 1.0 - theta)) / (1.0 - (zeta2 / m_zetan));
  }

  /** Draws the next rank: Gray's inversion of the Zipfian's cumulative distribution over one uniform draw. */
  std::size_t next(std::mt19937_64 &rng) const {
    const double uniform = std::uniform_real_distribution<double>{0.0, 1.0}(rng);
    const double scaled = uniform * m_zetan;
    if (scaled < 1.0) {
      return 0;
    }
    if (scaled < 1.0 + second_rank_weight(m_theta)) {
      return 1;
    }
    const auto rank = static_cast<std::size_t>(static_cast<double>(m_rank_count)
                                               * std::pow((m_eta * uniform) - m_eta + 1.0, m_alpha));
    return std::min(rank, m_rank_count - 1);
  }

 private:
  /** The weight Gray's sampler gives the second-hottest key: 1 / 2^theta. */
  static double second_rank_weight(double theta) { return std::pow(1.0 / 2, theta); }

  std::size_t m_rank_count;
  double m_theta;
  double m_zetan{0.0};
  double m_alpha{0.0};
  double m_eta{0.0};
};

/**
 * Fixed-size register value: exactly N bytes, no padding. Deliberately POD: the slot that wraps it is packed and its
 * bytes are compared as they are.
 */
template<std::size_t N>
struct Payload {
  std::array<std::uint8_t, N> body;
};

static_assert(sizeof(active_disk_paxos::Slot<Payload<PAYLOAD_CEILING>>) == commpass::registers::MAX_VALUE_SIZE / 2);

/** Everything main parsed, handed to the payload-templated benchmark. */
struct Config {
  std::string iface;
  std::string backend_token;
  std::string role_token;
  std::string dist_token;
  std::string reads_token;
  std::string dump_dir;
  std::optional<commpass::backends::Kind> backend;
  commpass::system::Role role{commpass::system::Role::MEMBER};
  std::uint64_t port{commpass::constants::DEFAULT_PORT};
  std::uint64_t get_percent{0};
  std::uint64_t registers{0};
  std::uint64_t outstanding{1};
  std::uint64_t ops{0};
  std::uint64_t warmup{0};
  std::uint64_t payload{0};
  bool zipf{false};
  bool fast_read{false};
  commpass::Commpass::RemoteNodesList peers;
};

/** Checks the shape of the parsed words. Throws `examples::args::Usage` on a bad one. */
void check(const Config &config) {
  if (config.port < 1 || config.port > MAX_PORT) {
    throw examples::args::Usage("port must be within 1-65535");
  }
  if (config.get_percent > PERCENT) {
    throw examples::args::Usage("get_pct must be within 0-100");
  }
  if (config.registers < 1 || config.registers > MAX_REGISTERS) {
    throw examples::args::Usage("registers must be within 1-4096");
  }
  if (config.outstanding < 1 || config.outstanding > MAX_OUTSTANDING) {
    throw examples::args::Usage("outstanding must be within 1-64");
  }
  // One operation per register per process at a time: N operations in flight need N registers.
  if (config.outstanding > config.registers) {
    throw examples::args::Usage("outstanding must not exceed registers: each operation in flight takes a register");
  }
  if (config.ops == 0) {
    throw examples::args::Usage("ops must be >= 1");
  }
}

/** Parses the thirteen positionals and the peers. Throws `examples::args::Usage` on a bad word. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
  config.backend_token = argv[BACKEND];
  config.role_token = argv[ROLE];
  config.backend = examples::args::parse_backend(config.backend_token);
  config.role = parse_role(config.role_token);
  config.port = examples::args::parse_count(argv[PORT], "port");
  config.get_percent = examples::args::parse_count(argv[GET_PERCENT], "get_pct");
  config.registers = examples::args::parse_count(argv[REGISTERS], "registers");
  config.dist_token = argv[DIST];
  config.reads_token = argv[READS];
  config.outstanding = examples::args::parse_count(argv[OUTSTANDING], "outstanding");
  config.ops = examples::args::parse_count(argv[OPS], "ops");
  config.warmup = examples::args::parse_count(argv[WARMUP], "warmup");
  config.payload = examples::args::parse_count(argv[PAYLOAD], "payload");
  config.dump_dir = argv[DUMP_DIR];
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, PEERS), 1);

  if (config.dist_token == "zipf") {
    config.zipf = true;
  } else if (config.dist_token != "uniform") {
    throw examples::args::Usage("dist must be zipf|uniform");
  }
  if (config.reads_token == "fast") {
    config.fast_read = true;
  } else if (config.reads_token != "ranked") {
    throw examples::args::Usage("reads must be ranked|fast");
  }
  check(config);
  return config;
}

/** The statistics of every register in the set, summed. */
template<typename Registers>
active_disk_paxos::Statistics total_of(const Registers &regs) {
  active_disk_paxos::Statistics total;
  for (const auto &reg : regs) {
    const auto &one = reg->statistics();
    total.operations += one.operations;
    total.reads += one.reads;
    total.fast_reads += one.fast_reads;
    total.attempts += one.attempts;
    total.aborts += one.aborts;
    total.refreshes += one.refreshes;
    total.rounds += one.rounds;
  }
  return total;
}

/** The counts of the measured window: the totals at its end, less those at its start. */
active_disk_paxos::Statistics difference(const active_disk_paxos::Statistics &now,
                                         const active_disk_paxos::Statistics &before) {
  return active_disk_paxos::Statistics{.operations = now.operations - before.operations,
                                       .reads = now.reads - before.reads,
                                       .fast_reads = now.fast_reads - before.fast_reads,
                                       .attempts = now.attempts - before.attempts,
                                       .aborts = now.aborts - before.aborts,
                                       .refreshes = now.refreshes - before.refreshes,
                                       .rounds = now.rounds - before.rounds};
}

/** The wall clock in milliseconds since the epoch: the clients' windows are compared across hosts with it. */
std::int64_t epoch_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

/** What one client measured: the samples, the window's length, its counts and its wall-clock bounds. */
struct Measured {
  std::vector<bench::Sample> samples;  ///< the measured operations, in completion order
  double seconds{0.0};                 ///< the window, from its opening to the last measured completion
  active_disk_paxos::Statistics window;
  std::int64_t load_start_ms{0};    ///< when this client started its load
  std::int64_t window_start_ms{0};  ///< when its window opened
  std::int64_t window_end_ms{0};    ///< when its last measured operation completed
};

/**
 * The closed loop of one client process: `outstanding` lanes, each with one operation in flight on a register no
 * other lane holds. A completion records its sample and frees its lane; the loop between two steps starts the next
 * operation on every free lane. The lanes never drain. The window opens at the first completion after `warmup` of
 * them and after `WARMUP_FLOOR` of load. It measures the `ops` operations started first inside it. The operations
 * started past those, and those of `keep_loading`, are load without a sample.
 */
template<std::size_t N>
class ClosedLoop {
 public:
  using Value = Payload<N>;
  using Registers = std::vector<std::unique_ptr<active_disk_paxos::AtomicRegister<Value>>>;

  /** A loop over `regs` with the mix of `config`, its streams seeded by this node's peer-list position. */
  ClosedLoop(commpass::Commpass &instance, Registers &regs, const Config &config, std::size_t my_index)
      // Deterministic per-node seeding: a re-run reproduces every client's sequence of keys and kinds.
      // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): reproducibility is the point
      : m_instance(instance), m_regs(regs), m_config(config), m_rng(SEED_BASE + my_index),
        m_zipfian(config.registers, ZIPF_THETA), m_uniform(0, config.registers - 1) {}

  /** Runs the warm-up and the measured window, and returns what the window measured. */
  Measured run() {
    m_samples.reserve(m_config.ops);
    m_load_start = std::chrono::steady_clock::now();
    m_measured.load_start_ms = epoch_ms();
    m_free_lanes = m_config.outstanding;
    while (m_measured_done < m_config.ops) {
      fill_lanes();
      (void) m_instance.step(STEP_WAIT);
    }

    m_measured.samples = std::move(m_samples);
    m_measured.seconds = std::chrono::duration<double>(m_window_end - m_window_start).count();
    m_measured.window = difference(m_at_window_end, m_at_window_start);
    return std::move(m_measured);
  }

  /** Starts an operation on every free lane, then steps the loop once: the load goes on between two steps. */
  void step_loaded() {
    fill_lanes();
    (void) m_instance.step(STEP_WAIT);
  }

  /** Keeps every lane busy, without a sample, until the harness reaps the process. */
  [[noreturn]] void keep_loading() {
    for (;;) {
      step_loaded();
    }
  }

 private:
  /** Starts an operation on every free lane. */
  void fill_lanes() {
    while (m_free_lanes > 0) {
      --m_free_lanes;
      issue();
    }
  }

  /** Opens the measured window once the warm-up has its completions and its time. */
  void maybe_begin_window(std::chrono::steady_clock::time_point now) {
    if (m_measuring || m_warmup_done < m_config.warmup || now - m_load_start < WARMUP_FLOOR) {
      return;
    }
    m_measuring = true;
    m_window_start = now;
    m_measured.window_start_ms = epoch_ms();
    m_at_window_start = total_of(m_regs);
  }

  /** The register of the next operation: a draw of the distribution among the idle ones. */
  std::size_t next_key() {
    std::size_t key = 0;
    for (int draw = 0; draw < KEY_DRAWS; ++draw) {
      key = m_config.zipf ? m_zipfian.next(m_rng) : m_uniform(m_rng);
      if (!m_regs[key]->busy()) {
        return key;
      }
    }
    // A hot key stays busy under a skewed draw: take the next idle register after the last draw.
    for (std::size_t step = 1; step <= m_regs.size(); ++step) {
      const std::size_t candidate = (key + step) % m_regs.size();
      if (!m_regs[candidate]->busy()) {
        return candidate;
      }
    }
    throw std::logic_error("adp_ycsb: no idle register for a free lane");
  }

  /** Fills the value of a write with fresh random bytes. */
  void randomize_value() {
    for (std::size_t offset = 0; offset < N; offset += sizeof(std::uint64_t)) {
      const std::uint64_t bits = m_rng();
      std::memcpy(m_value.body.data() + offset, &bits, std::min(sizeof(bits), N - offset));
    }
  }

  /** Starts one operation on an idle register; its completion frees the lane. */
  void issue() {
    const std::size_t key = next_key();
    const bool get = m_coin(m_rng) < static_cast<int>(m_config.get_percent);
    const bool measured = m_measuring && m_measured_issued < m_config.ops;
    if (measured) {
      ++m_measured_issued;
    }

    const auto start = std::chrono::steady_clock::now();
    const auto on_done = [this, get, measured, start](const Value &) {
      complete(get, measured, start);
    };
    if (get) {
      m_regs[key]->read_async(on_done);
    } else {
      randomize_value();
      m_regs[key]->write_async(m_value, on_done);
    }
  }

  /**
   * One operation completed: record it when measured, close the window at the last measured one, and free its lane.
   * The handle counted the operation before this callback, so the counts at the window's end include it.
   */
  void complete(bool get, bool measured, std::chrono::steady_clock::time_point start) {
    const auto now = std::chrono::steady_clock::now();
    if (measured) {
      m_samples.push_back({get ? 'g' : 'u', std::chrono::duration<double, std::micro>(now - start).count()});
      if (++m_measured_done == m_config.ops) {
        m_window_end = now;
        m_measured.window_end_ms = epoch_ms();
        m_at_window_end = total_of(m_regs);
      }
    } else {
      ++m_warmup_done;
      maybe_begin_window(now);
    }
    ++m_free_lanes;
  }

  commpass::Commpass &m_instance;
  Registers &m_regs;
  const Config &m_config;
  std::mt19937_64 m_rng;
  Zipfian m_zipfian;
  std::uniform_int_distribution<std::size_t> m_uniform;
  std::uniform_int_distribution<int> m_coin{0, PERCENT - 1};
  Value m_value{};

  std::uint64_t m_free_lanes{0};
  bool m_measuring{false};
  std::uint64_t m_warmup_done{0};
  std::uint64_t m_measured_issued{0};
  std::uint64_t m_measured_done{0};
  std::chrono::steady_clock::time_point m_load_start;
  std::chrono::steady_clock::time_point m_window_start;
  std::chrono::steady_clock::time_point m_window_end;
  active_disk_paxos::Statistics m_at_window_start;
  active_disk_paxos::Statistics m_at_window_end;
  std::vector<bench::Sample> m_samples;
  Measured m_measured;
};

/**
 * Prints and flushes a client's ADP-RESULT line. It holds the configuration, the protocol's counts over the window
 * and its bounds. Then come the throughput, the percentiles over all operations, the reads and the writes, and the
 * slowest operation. `serve` steps the loop while the samples sort, so the lanes stay loaded meanwhile.
 */
void print_result(const std::function<void()> &serve, const Config &config, std::size_t payload_bytes,
                  std::size_t replicas, const std::string &my_name, const Measured &measured) {
  const active_disk_paxos::Statistics &window = measured.window;
  std::vector<double> all_us;
  std::vector<double> get_us;
  std::vector<double> upd_us;
  all_us.reserve(measured.samples.size());
  for (const auto &sample : measured.samples) {
    all_us.push_back(sample.us);
    (sample.kind == 'g' ? get_us : upd_us).push_back(sample.us);
  }

  bench::sort_served(all_us, serve);
  bench::sort_served(get_us, serve);
  bench::sort_served(upd_us, serve);

  const double operations = window.operations == 0 ? 1.0 : static_cast<double>(window.operations);
  std::cout << "ADP-RESULT role=c node=" << my_name << " backend=" << config.backend_token
            << " member_role=" << config.role_token << " port=" << config.port << " replicas=" << replicas
            << " workload=" << config.get_percent << " registers=" << config.registers << " dist=" << config.dist_token
            << " reads=" << config.reads_token << " outstanding=" << config.outstanding << " payload=" << payload_bytes
            << " ops=" << config.ops << " warmup=" << config.warmup << " gets=" << get_us.size()
            << " updates=" << upd_us.size() << " fast_reads=" << window.fast_reads << " aborts=" << window.aborts
            << std::fixed << std::setprecision(RATIO_DIGITS)
            << " aborts_per_op=" << (static_cast<double>(window.aborts) / operations)
            << " refreshes_per_op=" << (static_cast<double>(window.refreshes) / operations)
            << " rounds_per_op=" << (static_cast<double>(window.rounds) / operations)
            << " load_start_ms=" << measured.load_start_ms << " window_start_ms=" << measured.window_start_ms
            << " window_end_ms=" << measured.window_end_ms << " window_ops=" << window.operations
            << " window_ms=" << (measured.seconds * MS_PER_SECOND);
  bench::print_rate(std::cout, window.operations, measured.seconds);
  bench::print_percentiles(std::cout, "", all_us);
  bench::print_percentiles(std::cout, "get_", get_us);
  bench::print_percentiles(std::cout, "upd_", upd_us);
  std::cout << " max_us=" << (all_us.empty() ? 0.0 : all_us.back()) << '\n' << std::flush;
}

/**
 * The names of `count` registers whose 16-bit ids differ: a register's id on the wire is the hash of its name, and two
 * names of one hash would be refused. A name whose id is taken gets a suffix until it is free. Every node computes the
 * same list, so they pair the same registers.
 */
std::vector<std::string> register_names(std::uint64_t count) {
  std::vector<std::string> names;
  std::set<std::uint16_t> taken;
  for (std::uint64_t index = 0; index < count; ++index) {
    std::string name = "p" + std::to_string(index);
    for (std::uint64_t suffix = 1; taken.contains(commpass::registers::register_id(name)); ++suffix) {
      name = "p" + std::to_string(index) + "." + std::to_string(suffix);
    }
    taken.insert(commpass::registers::register_id(name));
    names.push_back(std::move(name));
  }
  return names;
}

/**
 * Runs the benchmark for one payload size. It calls `init` with the role and the port and creates the register set,
 * the same on every node. Then a member serves; a client runs its closed loop, writes its dump and prints its line.
 */
template<std::size_t N>
int run_bench(const Config &config) {
  using Value = Payload<N>;

  // Change 1 of 7: busy polling with ADP_SPIN.
  // When ADP_SPIN is set, every wait policy is raised to HIGH_THROUGHPUT, so an idle process keeps polling the
  // network instead of sleeping. The options are built here, before init, so that the flag can be applied.
  // Why: AF_XDP was slow at low load, and we wanted to know how much of that was the time to wake up. Polling halves
  // its unloaded latency on the r320 but costs throughput under load, so it stays off by default.
  commpass::Commpass::Options options{.backend = config.backend,
                                      .role = config.role,
                                      .port = static_cast<std::uint16_t>(config.port)};

  if (std::getenv("ADP_SPIN") != nullptr) {
    options.system.power_level = commpass::async::Policy::HIGH_THROUGHPUT;
  }

  commpass::Commpass instance = commpass::Commpass::init(config.iface, config.peers, options);

  typename ClosedLoop<N>::Registers regs;
  regs.reserve(config.registers);
  const std::vector<std::string> names = register_names(config.registers);

  // Change 2 of 7: the backoff set at run time with ADP_BACKOFF.
  // The variable sets the backoff of every register, so a campaign can try many backoffs without a rebuild. When it
  // is not set, every register uses the default window of 20 microseconds to 2 milliseconds.
  // Why: that default collapses on 64 hot keys, and we needed to sweep other windows. Changes 3, 4 and 6 each add
  // one field to the end of the variable.
  active_disk_paxos::Backoff backoff{};

  if (const char *text = std::getenv("ADP_BACKOFF")) {
    // "<base_us>,<cap_us>[,<reset_after>[,<shrink>[,<reset_abort_rate>]]]"
    const std::string value(text);
    const std::size_t comma = value.find(',');
    const std::size_t second = value.find(',', comma + 1);

    backoff.base = std::chrono::microseconds(std::stoll(value.substr(0, comma)));
    backoff.cap = std::chrono::microseconds(std::stoll(value.substr(comma + 1, second - comma - 1)));

    // Change 3 of 7 (reset after N aborts): the third field, reset_after.
    if (second != std::string::npos) {
      const std::size_t third = value.find(',', second + 1);
      backoff.reset_after = std::stoull(value.substr(second + 1, third - second - 1));

      // Change 4 of 7 (adaptive backoff window): the fourth field, shrink. Any value above 0 turns the window on.
      if (third != std::string::npos) {
        const std::size_t fourth = value.find(',', third + 1);
        backoff.shrink = std::stoull(value.substr(third + 1, fourth - third - 1));

        // Change 6 of 7 (reset switch of the adaptive window): the fifth field, reset_abort_rate.
        if (fourth != std::string::npos) {
          backoff.reset_abort_rate = std::stod(value.substr(fourth + 1));
        }
      }
    }
  }

  for (const std::string &name : names) {
    regs.push_back(
        std::make_unique<active_disk_paxos::AtomicRegister<Value>>(instance, name, config.fast_read, backoff));
  }

  const std::string my_name = instance.local_system().name();
  std::size_t my_index = 0;
  try {
    my_index = examples::args::index_of(config.peers, my_name);
  } catch (const examples::args::Usage &) {
    std::cerr << my_name << ": not in the peer list\n";
    return 1;
  }
  if (config.role != commpass::system::Role::CLIENT) {
    instance.run();  // a member serves forever (reaped by the harness)
    return 0;
  }

  std::this_thread::sleep_for(bench::PEER_SETTLE);  // let the members reach their loops
  ClosedLoop<N> loop(instance, regs, config, my_index);
  const Measured measured = loop.run();

  if (!bench::write_latency_dump(config.dump_dir, my_name, measured.samples)) {
    std::cerr << my_name << ": failed to write " << config.dump_dir << "/" << my_name << ".csv\n";
    return 1;  // no ADP-RESULT line: the harness fails the run
  }
  print_result([&loop] { loop.step_loaded(); }, config, N, regs.front()->replicas(), my_name, measured);

  // Keep the load on until the harness reaps us. A client that stopped, or only served, would leave the clients still
  // in their windows with less load than the point claims.
  loop.keep_loading();
}

}  // namespace

/** Parses the command line, then runs the benchmark instantiated for the payload size. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);

  Config config;
  try {
    config = parse(argc, argv);
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << "\nusage: " << argv[0] << USAGE;
    return 1;
  }

  try {
    switch (config.payload) {
      case 8: return run_bench<8>(config);
      case 16: return run_bench<16>(config);
      case 64: return run_bench<64>(config);
      case 256: return run_bench<256>(config);
      case PAYLOAD_CEILING: return run_bench<PAYLOAD_CEILING>(config);
      default: std::cerr << "payload must be one of 8|16|64|256|488 (bytes)\n"; return 1;
    }
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
