#include "abd_classic_core.h"
#include "args.h"
#include "backends/backend.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "latency_dump.h"
#include "utils/error.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/*
 * abd_classic: the register benchmark on classic install-if-greater ABD (`abd_classic_core.h`). There is no library
 * register underneath: the example holds the wire protocol and the replica rule, on raw routines. It runs the same
 * YCSB-shaped load as `abd_ycsb`: a get/update mix drawn by coin, per-operation latencies dumped to
 * <dump_dir>/<node>.csv. It prints a `DSM-RESULT` line of the same shape, with mode=classic and its own `servers`
 * field. The first <servers> peers
 * host the replica, every later peer is a client process. Run: `abd_classic <iface> <udp|afxdp|rdma|auto> <port>
 * <servers> <get_pct 0-100> <ops> <warmup> <dump_dir> name=ip[:port] [name=ip[:port] ...]`. Each client prints
 * `DSM-RESULT role=c ... mode=classic ...`.
 */

// The cluster is split: the first `<servers>` peer-list entries host the replica and only serve, every entry behind
// them is a client process that issues operations and hosts nothing. Several client processes may share a host: that
// is what the `<port>` positional and the `name=ip:port` peer entries are for. So this binary can drive the same
// topology of 3 servers and 16 clients as `abd_ycsb`.
//
// The client is event-driven, as the VR example's: operations are chained from completion callbacks (the callback
// issues the next operation). The measuring node drives the protocol with `reg.poll()` instead of `Commpass::run()`:
// one step of the loop plus the retransmission check.
//
// The <warmup> operations run after the settle and before the clock starts, chained exactly like the measured ones.
// They are recorded nowhere: not in the dump, not in ops, not in any percentile or throughput field. The positional and
// its rationale are those of `abd_ycsb`: the reference DM-ABD runs warm up before measuring. A warmup of 0 reproduces
// the warmup-free behavior exactly.

namespace {

/** The positional words. */
enum Word : int {
  IFACE = 1,
  BACKEND = 2,
  PORT = 3,
  SERVERS = 4,
  GET_PERCENT = 5,
  OPS = 6,
  WARMUP = 7,
  DUMP_DIR = 8,
  PEERS = 9
};

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <port> <servers> <get_pct 0-100> <ops> <warmup> <dump_dir> name=ip[:port] [name=ip[:port] ...]\n";

/** The largest port. */
constexpr std::uint64_t MAX_PORT = 65535;

/** A percentage's bound; the coin draws 0..99. */
constexpr int PERCENT = 100;

/** The per-process seed's base ("CLAS"); the peer-list position is added. */
constexpr std::uint64_t SEED_BASE = 0x434C4153ULL;

/** One step of the loop while the chain is in flight. */
constexpr auto POLL = std::chrono::milliseconds(1);

using Register = abd_classic::AtomicRegister<std::uint16_t>;

/** The command line, parsed and checked. */
struct Config {
  std::string iface;
  std::string backend_token;
  std::optional<commpass::backends::Kind> backend;
  std::uint64_t port{0};
  std::uint64_t servers{0};
  std::uint64_t get_percent{0};
  std::uint64_t ops{0};
  std::uint64_t warmup{0};
  std::string dump_dir;
  commpass::Commpass::RemoteNodesList peers;
};

/** Parses the eight positionals and the peers, then checks their shape. Throws `examples::args::Usage` on a bad command
 * line. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
  config.backend_token = argv[BACKEND];
  config.backend = examples::args::parse_backend(config.backend_token);
  config.port = examples::args::parse_count(argv[PORT], "port");
  config.servers = examples::args::parse_count(argv[SERVERS], "servers");
  config.get_percent = examples::args::parse_count(argv[GET_PERCENT], "get_pct");
  config.ops = examples::args::parse_count(argv[OPS], "ops");
  config.warmup = examples::args::parse_count(argv[WARMUP], "warmup");
  config.dump_dir = argv[DUMP_DIR];
  // Peer entries pass through verbatim: `name=ip` and `name=ip:port` are both the library's to parse
  // (`system::parse_endpoint`).
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, PEERS), 1);

  if (config.port < 1 || config.port > MAX_PORT) {
    throw examples::args::Usage("port must be within 1-65535");
  }
  if (config.servers < 1 || config.servers >= config.peers.size()) {
    throw examples::args::Usage("servers must be between 1 and " + std::to_string(config.peers.size() - 1)
                                + " (the peers behind them are the clients, and there must be one)");
  }
  if (config.get_percent > PERCENT) {
    throw examples::args::Usage("get_pct must be within 0-100");
  }
  if (config.ops == 0) {
    throw examples::args::Usage("ops must be >= 1");
  }

  // A quorum of one completes every operation synchronously, so a closed loop chained from completion callbacks
  // would recurse <ops> deep. The protocol is exercised network-free by the test; the benchmark wants a wire.
  if (config.peers.size() < 2) {
    throw examples::args::Usage(
        "abd_classic needs at least 2 peers (the closed loop chains from completion callbacks, which need a wire)");
  }

  return config;
}

/**
 * The get/update mix a client issues, chained from completion callbacks: the callback records the latency (when
 * recording) and issues the next operation right there, as the VR example's client does. With remote peers present a
 * completion always arrives through a packet, so the chain unwinds between operations instead of recursing.
 */
class MixedLoad {
 public:
  /** A load over `reg` that draws its coin from `rng`: a get with probability `get_percent` in 100, else an update. */
  MixedLoad(Register &reg, std::mt19937_64 &rng, std::uint64_t get_percent)
      : m_reg(reg), m_rng(rng), m_get_percent(static_cast<int>(get_percent)) {}

  /** Runs `count` operations of the mix and records none: the warm-up. The coin stream advances as the measured run's
   * would. */
  void warm_up(std::uint64_t count) {
    m_recording = false;
    run(count);
  }

  /**
   * Runs `count` operations of the mix, each sampled around the operation alone.
   * \return the samples in operation order and the seconds the loop took
   */
  std::pair<std::vector<bench::Sample>, double> measure(std::uint64_t count) {
    m_recording = true;
    m_samples.clear();
    m_samples.reserve(count);
    const auto start = std::chrono::steady_clock::now();
    run(count);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return {std::move(m_samples), seconds};
  }

 private:
  /** Runs the chain: issues the first operation, then steps the loop until every operation has completed. */
  void run(std::uint64_t count) {
    m_count = count;
    m_issued = 0;
    m_completed = 0;
    if (count == 0) {
      return;
    }
    issue_next();
    while (m_completed < m_count) {
      m_reg.poll(POLL);
    }
  }

  /** Issues the next operation. The coin (and the value it implies) is drawn before the clock starts, so what is
   * measured is the operation, not the draw. */
  void issue_next() {
    ++m_issued;
    m_kind = m_coin(m_rng) < m_get_percent ? 'g' : 'u';
    const auto value = static_cast<std::uint16_t>(m_issued);
    m_op_start = std::chrono::steady_clock::now();
    if (m_kind == 'g') {
      m_reg.read([this](std::uint16_t) { on_complete(); });
    } else {
      m_reg.write(value, [this] { on_complete(); });
    }
  }

  /** Handles a completion: records the sample when recording, counts it, and issues the next operation while any is
   * left. */
  void on_complete() {
    if (m_recording) {
      const auto end = std::chrono::steady_clock::now();
      m_samples.push_back({m_kind, std::chrono::duration<double, std::micro>(end - m_op_start).count()});
    }
    ++m_completed;
    if (m_issued < m_count) {
      issue_next();
    }
  }

  Register &m_reg;
  std::mt19937_64 &m_rng;
  const int m_get_percent;
  std::uniform_int_distribution<int> m_coin{0, PERCENT - 1};
  bool m_recording{false};
  std::uint64_t m_count{0};
  std::uint64_t m_issued{0};
  std::uint64_t m_completed{0};
  char m_kind{'g'};
  std::chrono::steady_clock::time_point m_op_start;
  std::vector<bench::Sample> m_samples;
};

/** A run's latencies in microseconds, each vector sorted: every operation, the gets, the updates. */
struct Latencies {
  std::vector<double> all_us;
  std::vector<double> get_us;
  std::vector<double> upd_us;
};

/**
 * The samples by kind, sorted. Each sort runs off the loop thread while this thread keeps stepping the loop, the way
 * every register benchmark sorts (\see bench::sort_served).
 */
Latencies sorted_by_kind(commpass::Commpass &instance, const std::vector<bench::Sample> &samples) {
  Latencies latencies;
  latencies.all_us.reserve(samples.size());
  for (const auto &sample : samples) {
    latencies.all_us.push_back(sample.us);
    (sample.kind == 'g' ? latencies.get_us : latencies.upd_us).push_back(sample.us);
  }

  const auto serve = [&instance] {
    (void) instance.step(std::chrono::milliseconds(1));
  };
  bench::sort_served(latencies.all_us, serve);
  bench::sort_served(latencies.get_us, serve);
  bench::sort_served(latencies.upd_us, serve);
  return latencies;
}

/** Prints and flushes a client's `DSM-RESULT` line. `warmup_fast_reads` comes off the register's cumulative count, so
 * the field never exceeds the gets. */
void print_result(const Config &config, const std::string &my_name, const Register &reg,
                  std::uint64_t warmup_fast_reads, double seconds, const Latencies &latencies) {
  std::cout << "DSM-RESULT role=c node=" << my_name << " backend=" << config.backend_token
            << " mode=classic port=" << config.port << " workload=" << config.get_percent
            << " servers=" << reg.replicas() << " registers=1 payload=" << sizeof(std::uint16_t)
            << " ops=" << config.ops << " warmup=" << config.warmup << " gets=" << latencies.get_us.size()
            << " updates=" << latencies.upd_us.size() << " fast_reads=" << (reg.fast_reads() - warmup_fast_reads);
  bench::print_rate(std::cout, config.ops, seconds);
  bench::print_percentiles(std::cout, "", latencies.all_us);
  bench::print_percentiles(std::cout, "get_", latencies.get_us);
  bench::print_percentiles(std::cout, "upd_", latencies.upd_us);

  // This process never exits on its own (it serves the protocol on after the line), so the harness only sees the line
  // if it is flushed here.
  std::cout << '\n' << std::flush;
}

/**
 * Runs a client: the settle, the warm-up, the measured load, the dump, the `DSM-RESULT` line.
 * \return false when the dump could not be written: no line is printed, so the harness fails the run
 */
bool run_client(commpass::Commpass &instance, Register &reg, const Config &config, const std::string &my_name,
                std::size_t my_index) {
  std::this_thread::sleep_for(bench::PEER_SETTLE);  // let peers reach their loops

  // Deterministic per-process seeding, by peer-list position: a re-run reproduces every client's exact kind sequence.
  // No two clients share a stream, co-hosted ones included, since the position is per entry.
  // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): reproducibility is the point
  std::mt19937_64 rng(SEED_BASE + my_index);
  MixedLoad load(reg, rng, config.get_percent);

  // The warm-up, before the clock. The reference DM-ABD runs warm up before measuring, so a clock that started on a
  // cold path would not be comparing like with like. A warmup of 0 skips the chain and leaves the coin stream
  // untouched: the measured sequence is then exactly the warmup-free one.
  load.warm_up(config.warmup);
  // The register counts fast reads cumulatively, so the warmup's share must come off the summary or fast_reads could
  // exceed gets. Snapshot it here.
  const std::uint64_t warmup_fast_reads = reg.fast_reads();

  const auto [samples, seconds] = load.measure(config.ops);

  // Every sample, on this node, in operation order: a CDF needs the raw distribution, which no percentile summary
  // can reconstruct. The file is byte-identical to the dump of `abd_ycsb`: the two share the writer.
  if (!bench::write_latency_dump(config.dump_dir, my_name, samples)) {
    std::cerr << my_name << ": failed to write " << config.dump_dir << "/" << my_name << ".csv\n";
    return false;
  }
  print_result(config, my_name, reg, warmup_fast_reads, seconds, sorted_by_kind(instance, samples));
  return true;
}

}  // namespace

/** Parses the command line, calls `init` and builds the handle over the run's server set. Then a server serves; a
 * client runs its warm-up and its measured run, writes its dump and prints its line. */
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
    commpass::Commpass instance = commpass::Commpass::init(
        config.iface, config.peers,
        commpass::Commpass::Options{.backend = config.backend, .port = static_cast<std::uint16_t>(config.port)});
    // The replica set is this run's own split of the peer list, not the library's `system::Role`. The classic plane
    // owns its protocol end to end and never builds a register engine, which is the only thing `Options::role` governs.
    // The handle registers the one receive routine that serves both protocol halves on a server and delivers replies on
    // a client.
    const auto server_set = abd_classic::server_names(config.peers, config.servers);
    Register reg(instance, server_set);

    const std::string my_name = instance.local_system().name();
    std::size_t my_index = 0;
    try {
      my_index = examples::args::index_of(config.peers, my_name);
    } catch (const examples::args::Usage &) {
      std::cerr << my_name << ": not in the peer list\n";
      return 1;
    }

    if (reg.serves()) {
      instance.run();  // pure replica: serve forever (reaped by the harness)
    }

    if (!run_client(instance, reg, config, my_name, my_index)) {
      return 1;
    }

    // Stay up until the harness reaps us. This process hosts no replica, so nobody needs its votes; what would distort
    // the run is leaving. The other clients are still measuring, several of them on this very host. A process that
    // exits early hands them back its share of the CPU (and its servers' load) mid-measurement. `run()` dispatches the
    // full routine chain and issues no client operations of its own.
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
