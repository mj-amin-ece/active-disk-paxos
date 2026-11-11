#include "abd_core.h"
#include "abd_mode.h"
#include "args.h"
#include "backends/backend.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "latency_dump.h"
#include "runtime/registers/message.h"
#include "system/role.h"
#include "utils/constants.h"
#include "utils/error.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/*
 * abd_ycsb: the SWARM-style YCSB benchmark of the CAS-ABD register (`abd_core.h`). Closed-loop clients issue a
 * get/update mix over a set of registers whose keys are drawn Zipfian (theta 0.99) or uniform. Workload A is
 * get_pct=50, B is get_pct=95. Each client records every operation's kind and latency and dumps them to
 * <dump_dir>/<node>.csv, what a latency-CDF figure needs. Run: `abd_ycsb <iface> <udp|afxdp|rdma|auto>
 * <auto|message|onesided> <role member|client> <port> <get_pct 0-100> <registers> <zipf|uniform> <clients> <ops>
 * <warmup> <payload 2|16|64|128|256|504> <dump_dir> name=ip[:port] ...`. Each client prints `DSM-RESULT role=c ...`.
 */

// Roles are explicit: `<role>` is this process's membership role. A `member` hosts a replica of every register, serves
// and votes. A `client` hosts nothing and only issues operations (`system::Role::CLIENT`, quorum-neutral). Together
// with `<port>` and `name=ip:port` peer entries that is what lets one host run several client processes against a
// small replica set, which is the SWARM topology. A client-role process always runs the load loop. A member-role one
// falls back to the peer-list rule the single-process runs use: the first `<clients>` entries run the loop, the rest
// only serve. So `<clients>` = 0 is what a role-explicit deployment passes.
//
// The payload is a compile-time choice over a fixed set of 2, 16, 64, 128, 256 and 504 bytes. The smallest, 2 B, is
// the one-sided `CasWord` cap, and 256 B is the top of the SWARM payload sweep. The largest, 504 B, is the message
// plane's own ceiling. A `Stamped<Payload<504>>` is exactly 512 B, the cas budget (expected||desired in one packet),
// pinned by a static_assert.
//
// The <warmup> operations of the same mix run after the settle and before the clock starts. They are recorded nowhere:
// not in the dump, not in ops, not in any percentile or throughput field. The reference DM-ABD runs warm up before
// measuring, so a warmup here is what keeps the comparison fair. A warmup of 0 reproduces the warmup-free behavior
// exactly.
//
// The <mode> word (`abd::parse_mode` in `abd_mode.h`). `onesided` forces the one-sided CAS-ABD plane on every register,
// with the requirements it has in `abd` and two more, each with an error of its own. The payload must be the 2-byte
// `CasWord` cap, which `parse` checks. The register count must fit the cluster's one-sided word budget, which
// `run_bench` checks after `init`. Under `auto` each register goes through `with_auto`: it takes the one-sided plane
// while the capability and the word budget allow, and the message plane otherwise.

namespace {

/** The positional words. */
enum Word : int {
  IFACE = 1,
  BACKEND = 2,
  MODE = 3,
  ROLE = 4,
  PORT = 5,
  GET_PERCENT = 6,
  REGISTERS = 7,
  DIST = 8,
  CLIENTS = 9,
  OPS = 10,
  WARMUP = 11,
  PAYLOAD = 12,
  DUMP_DIR = 13,
  PEERS = 14
};

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <auto|message|onesided> <role member|client> <port> <get_pct 0-100> <registers>"
    " <zipf|uniform> <clients> <ops> <warmup> <payload 2|16|64|128|256|504> <dump_dir> name=ip[:port] [name=ip[:port] ...]\n";

/** The largest port. */
constexpr std::uint64_t MAX_PORT = 65535;

/** A percentage's bound; the coin draws 0..99. */
constexpr int PERCENT = 100;

/** YCSB's default skew. */
constexpr double ZIPF_THETA = 0.99;

/** The per-process seed's base ("YCSB"); the peer-list position is added. */
constexpr std::uint64_t SEED_BASE = 0x59435342ULL;

/**
 * The largest payload the message plane carries. The wire value is the packed (8-byte tag, value) pair, and a cas
 * ships expected||desired in one packet, so the pair caps at half the register budget (512 bytes).
 */
constexpr std::size_t MESSAGE_PAYLOAD_CEILING = 504;

/**
 * Parses the membership role, which the library needs before discovery. A CLIENT hosts no replica slot, never serves
 * and is counted in no quorum, so a cluster of 3 members and 16 clients still runs a quorum of 2. Throws
 * `examples::args::Usage` on another word.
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
 * The standard YCSB Zipfian sampler (Gray et al., "Quickly generating billion-record synthetic databases"),
 * self-contained: draws a rank in [0, rank_count) where rank 0 is the hottest key, with skew theta. No key scrambling:
 * register i is rank i on every node, so all clients share the same hot registers. That is the contention YCSB's
 * Zipfian is meant to create.
 */
class Zipfian {
 public:
  /** A sampler over `rank_count` ranks with skew `theta`: the constants of Gray's inversion, computed once. */
  Zipfian(std::size_t rank_count, double theta) : m_rank_count(rank_count), m_theta(theta) {
    for (std::size_t rank = 1; rank <= rank_count; ++rank) {  // zeta(rank_count, theta), Gray's zetan: the normaliser
      m_zetan += 1.0 / std::pow(static_cast<double>(rank), theta);
    }
    m_alpha = 1.0 / (1.0 - theta);
    const double zeta2 = 1.0 + second_rank_weight(theta);  // zeta(2, theta): the first two ranks' weight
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
    return std::min(rank, m_rank_count - 1);  // guard the floating-point edge at uniform -> 1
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
 * Fixed-size register value: exactly N bytes, no padding, no indirection. Deliberately POD (no member initializer):
 * `Stamped<Payload<N>>` must accept the packed attribute, and the planes memcpy the bytes. Both require a trivial
 * type. `Payload{}` still value-initializes the body to zero.
 */
template<std::size_t N>
struct Payload {
  std::array<std::uint8_t, N> body;
};

static_assert(sizeof(Payload<2>) == 2 && sizeof(Payload<256>) == 256);
// The ceiling by construction: the offered set ends exactly at the message plane's cas budget, and this assert pins
// the arithmetic the ceiling rests on.
static_assert(sizeof(abd::Stamped<Payload<MESSAGE_PAYLOAD_CEILING>>) == commpass::registers::MAX_VALUE_SIZE / 2);

/** Everything main parsed, handed to the payload-templated benchmark. */
struct Config {
  std::string iface;
  std::string backend_token;
  std::string mode_token;
  std::string role_token;
  std::string dist_token;
  std::string dump_dir;
  std::optional<commpass::backends::Kind> backend;
  std::optional<abd::Plane> mode;
  commpass::system::Role role{commpass::system::Role::MEMBER};
  std::uint64_t port{commpass::constants::DEFAULT_PORT};
  std::uint64_t get_percent{0};
  std::uint64_t registers{0};
  std::uint64_t clients{0};
  std::uint64_t ops{0};
  std::uint64_t warmup{0};
  std::uint64_t payload{0};
  bool zipf{false};
  commpass::Commpass::RemoteNodesList peers;
};

/** Parses the thirteen positionals and the peers, then checks their shape. Throws `examples::args::Usage` on a bad
 * word. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
  config.backend_token = argv[BACKEND];
  config.mode_token = argv[MODE];
  config.role_token = argv[ROLE];

  config.backend = examples::args::parse_backend(config.backend_token);
  config.mode = abd::parse_mode(config.mode_token);
  config.role = parse_role(config.role_token);
  config.port = examples::args::parse_count(argv[PORT], "port");
  config.get_percent = examples::args::parse_count(argv[GET_PERCENT], "get_pct");
  config.registers = examples::args::parse_count(argv[REGISTERS], "registers");
  config.dist_token = argv[DIST];
  config.clients = examples::args::parse_count(argv[CLIENTS], "clients");
  config.ops = examples::args::parse_count(argv[OPS], "ops");
  config.warmup = examples::args::parse_count(argv[WARMUP], "warmup");
  config.payload = examples::args::parse_count(argv[PAYLOAD], "payload");
  config.dump_dir = argv[DUMP_DIR];
  // Peer entries pass through verbatim: `name=ip` and `name=ip:port` are both the library's to parse
  // (`system::parse_endpoint`).
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, PEERS), 1);

  if (config.port < 1 || config.port > MAX_PORT) {
    throw examples::args::Usage("port must be within 1-65535");
  }
  if (config.get_percent > PERCENT) {
    throw examples::args::Usage("get_pct must be within 0-100");
  }
  if (config.registers < 1) {
    throw examples::args::Usage("registers must be >= 1");
  }
  if (config.dist_token == "zipf") {
    config.zipf = true;
  } else if (config.dist_token != "uniform") {
    throw examples::args::Usage("dist must be zipf|uniform");
  }

  // 0 is legal and is what a role-explicit deployment passes: the load then comes from the CLIENT-role processes alone
  // and every member only serves.
  if (config.clients > config.peers.size()) {
    throw examples::args::Usage("clients must be between 0 and the " + std::to_string(config.peers.size()) + " peers");
  }
  if (config.ops == 0) {
    throw examples::args::Usage("ops must be >= 1");
  }

  // The one-sided payload cap is knowable before init: fail fast and clearly.
  if (config.mode == abd::Plane::ONE_SIDED && config.payload != abd::CasWord::MAX_VALUE_BYTES) {
    throw examples::args::Usage("onesided caps the payload at " + std::to_string(abd::CasWord::MAX_VALUE_BYTES)
                                + " bytes (the CAS-word packing); pass payload=2");
  }

  return config;
}

/** The get/update mix over the register set: the per-node key and coin streams. */
template<std::size_t N>
class MixedLoad {
 public:
  using Value = Payload<N>;
  using Registers = std::vector<abd::AtomicRegister<Value>>;

  /** A load over `regs` with the mix of `config`, its streams seeded by this node's peer-list position. */
  MixedLoad(Registers &regs, const Config &config, std::size_t my_index)
      // Deterministic per-node seeding, by peer-list position: a re-run reproduces every client's exact sequence of
      // keys and kinds, and no two clients share a stream.
      // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): reproducibility is the point
      : m_regs(regs), m_config(config), m_rng(SEED_BASE + my_index), m_zipfian(config.registers, ZIPF_THETA),
        m_uniform(0, config.registers - 1) {}

  /** Runs `count` operations of the mix and records none: the warm-up. The streams advance as the measured run's
   * would. */
  void warm_up(std::uint64_t count) {
    for (std::uint64_t index = 0; index < count; ++index) {
      const std::size_t key = next_key();
      const bool get = next_is_get();
      if (!get) {
        stamp(index);
      }
      issue(key, get);
    }
  }

  /**
   * Runs `count` operations of the mix, each sampled around the operation alone.
   * \return the samples in operation order and the seconds the loop took
   */
  std::pair<std::vector<bench::Sample>, double> measure(std::uint64_t count) {
    std::vector<bench::Sample> samples;
    samples.reserve(count);
    const auto start = std::chrono::steady_clock::now();
    for (std::uint64_t index = 0; index < count; ++index) {
      const std::size_t key = next_key();
      const bool get = next_is_get();
      if (!get) {
        stamp(index);
      }
      const auto before = std::chrono::steady_clock::now();
      issue(key, get);
      const auto after = std::chrono::steady_clock::now();
      samples.push_back({get ? 'g' : 'u', std::chrono::duration<double, std::micro>(after - before).count()});
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return {std::move(samples), seconds};
  }

 private:
  /** The register the next operation acts on: a Zipfian or a uniform draw. */
  std::size_t next_key() { return m_config.zipf ? m_zipfian.next(m_rng) : m_uniform(m_rng); }

  /** The coin: whether the next operation is a get. */
  bool next_is_get() { return m_coin(m_rng) < static_cast<int>(m_config.get_percent); }

  /** Writes an update's counter pattern into the value: the operation index little-endian up front, the fill behind. */
  void stamp(std::uint64_t index) {
    m_value.body.fill(static_cast<std::uint8_t>(index));
    std::memcpy(m_value.body.data(), &index, std::min(sizeof(index), N));
  }

  /** Issues one blocking operation on register `key`: a linearizable read, or a write of the stamped value. */
  void issue(std::size_t key, bool get) {
    if (get) {
      (void) m_regs[key].read();
    } else {
      m_regs[key].write(m_value);
    }
  }

  Registers &m_regs;
  const Config &m_config;
  std::mt19937_64 m_rng;
  Zipfian m_zipfian;
  std::uniform_int_distribution<std::size_t> m_uniform;
  std::uniform_int_distribution<int> m_coin{0, PERCENT - 1};
  Value m_value{};
};

/** The fast reads of every register in the set, summed. */
template<typename Register>
std::uint64_t fast_reads_of(const std::vector<Register> &regs) {
  std::uint64_t total = 0;
  for (const auto &reg : regs) {
    total += reg.fast_reads();
  }
  return total;
}

/**
 * Prints and flushes a client's DSM-RESULT line: the configuration, the counts, the throughput, and the percentiles
 * over all operations, over the gets and over the updates. The samples are sorted off the loop thread while `instance`
 * keeps serving.
 */
void print_result(commpass::Commpass &instance, const Config &config, std::size_t payload_bytes,
                  const std::string &my_name, const std::vector<bench::Sample> &samples, double seconds,
                  std::uint64_t fast_reads) {
  std::vector<double> all_us;
  std::vector<double> get_us;
  std::vector<double> upd_us;
  all_us.reserve(samples.size());
  for (const auto &sample : samples) {
    all_us.push_back(sample.us);
    (sample.kind == 'g' ? get_us : upd_us).push_back(sample.us);
  }

  // Sorted off the loop thread while the loop keeps serving: a client that is also a replica never holds its loop for
  // the engine's liveness bound.
  const auto serve = [&instance] {
    (void) instance.step(std::chrono::milliseconds(1));
  };
  bench::sort_served(all_us, serve);
  bench::sort_served(get_us, serve);
  bench::sort_served(upd_us, serve);

  std::cout << "DSM-RESULT role=c node=" << my_name << " backend=" << config.backend_token
            << " mode=" << config.mode_token << " member_role=" << config.role_token << " port=" << config.port
            << " workload=" << config.get_percent << " registers=" << config.registers << " dist=" << config.dist_token
            << " payload=" << payload_bytes << " ops=" << config.ops << " warmup=" << config.warmup
            << " gets=" << get_us.size() << " updates=" << upd_us.size() << " fast_reads=" << fast_reads;
  bench::print_rate(std::cout, config.ops, seconds);
  bench::print_percentiles(std::cout, "", all_us);
  bench::print_percentiles(std::cout, "get_", get_us);
  bench::print_percentiles(std::cout, "upd_", upd_us);

  // This process never exits on its own (it serves forever after), so the harness only sees the line if it is flushed
  // here.
  std::cout << '\n' << std::flush;
}

/**
 * Runs the benchmark for one payload size. It calls `init` with the role and the port, checks the one-sided word
 * budget and creates the register set, in the same order on every node. Then a server serves; a client runs its
 * warm-up and its measured run, writes its dump and prints its line.
 */
template<std::size_t N>
int run_bench(const Config &config) {
  using Value = Payload<N>;

  commpass::Commpass instance =
      commpass::Commpass::init(config.iface, config.peers,
                               commpass::Commpass::Options{.backend = config.backend,
                                                           .role = config.role,
                                                           .port = static_cast<std::uint16_t>(config.port)});

  // The forced one-sided plane's word budget is only knowable after `init` (the replicas advertise their atomic planes
  // during discovery). It is checked before any register exists, so the error names the whole request, not the
  // register that happened to exhaust the budget.
  if (config.mode == abd::Plane::ONE_SIDED && config.registers > instance.one_sided_words_left()) {
    std::cerr << "onesided: " << config.registers << " registers need " << config.registers
              << " one-sided words, but the cluster has " << instance.one_sided_words_left() << " left\n";
    return 1;
  }

  // Every node creates the same registers in the same order: the creation contract, exactly as in `abd`. The id is
  // the name's hash, and creation order fixes the one-sided word index, so a mismatch would silently pair different
  // words.
  std::vector<abd::AtomicRegister<Value>> regs;
  regs.reserve(config.registers);
  for (std::uint64_t index = 0; index < config.registers; ++index) {
    const std::string name = "y" + std::to_string(index);
    if (config.mode) {
      regs.push_back(abd::AtomicRegister<Value>(instance, name, *config.mode));
    } else {
      regs.push_back(abd::AtomicRegister<Value>::with_auto(instance, name));
    }
  }

  // Who generates load. A CLIENT-role process always does: it hosts no replica, so serving is not even an option for
  // it. A MEMBER-role process falls back to the peer-list position rule. The rule is identical on every node, the list
  // being the argv list the harness passes to all of them. So the runs of one process per host need no role word
  // beyond `member`.
  const std::string my_name = instance.local_system().name();
  std::size_t my_index = 0;
  try {
    my_index = examples::args::index_of(config.peers, my_name);
  } catch (const examples::args::Usage &) {
    std::cerr << my_name << ": not in the peer list\n";
    return 1;
  }
  const bool generates_load = config.role == commpass::system::Role::CLIENT || my_index < config.clients;
  if (!generates_load) {
    instance.run();  // pure server: serve forever (reaped by the harness)
  }

  std::this_thread::sleep_for(bench::PEER_SETTLE);  // let peers reach their loops
  MixedLoad<N> load(regs, config, my_index);
  // The warm-up, before the clock. The reference DM-ABD runs warm up before measuring, so a clock that started on a
  // cold path would not be comparing like with like. A warmup of 0 leaves the streams untouched: the measured sequence
  // is then exactly the warmup-free one.
  load.warm_up(config.warmup);
  // The registers count fast reads cumulatively, so the warmup's share must come off the summary or fast_reads could
  // exceed gets. Snapshot it here.
  const std::uint64_t warmup_fast_reads = fast_reads_of(regs);
  const auto [samples, seconds] = load.measure(config.ops);

  // Every sample, on this node, in operation order: a CDF needs the raw distribution, which no percentile summary
  // can reconstruct. The harness fetches the file afterwards. Co-hosted client processes carry distinct peer-list
  // names, so they write distinct files.
  if (!bench::write_latency_dump(config.dump_dir, my_name, samples)) {
    std::cerr << my_name << ": failed to write " << config.dump_dir << "/" << my_name << ".csv\n";
    return 1;  // no DSM-RESULT line: the harness fails the run
  }
  print_result(instance, config, N, my_name, samples, seconds, fast_reads_of(regs) - warmup_fast_reads);

  // Keep serving as a passive replica until the harness reaps us: the clients still measuring need this node's quorum
  // votes. `run()` dispatches the full routine chain and issues no client operations of its own.
  instance.run();
  return 0;
}

}  // namespace

/** Parses the command line, then runs the benchmark instantiated for the payload size. */
int main(int argc, char **argv) {
  // The example backends are registered before the first init.
  examples::args::register_example_backends();
  // Line-buffered record lines: the library leaves stdout alone.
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
      case 2: return run_bench<2>(config);
      case 16: return run_bench<16>(config);
      case 64: return run_bench<64>(config);
      case 128: return run_bench<128>(config);
      case 256: return run_bench<256>(config);
      case MESSAGE_PAYLOAD_CEILING: return run_bench<MESSAGE_PAYLOAD_CEILING>(config);
      default: std::cerr << "payload must be one of 2|16|64|128|256|504 (bytes)\n"; return 1;
    }
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
