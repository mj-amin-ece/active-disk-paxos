#include "abd_core.h"
#include "abd_mode.h"
#include "args.h"
#include "backends/backend.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

/*
 * abd: the register benchmark on CAS-ABD (`abd_core.h`). Every node is a replica; the first <writers> peers write,
 * the next <readers> read, the rest only serve. A writer runs <ops> linearizable writes, a reader <ops> linearizable
 * reads, each timed. The value is a uint16_t so the same binary is comparable across the planes, the one-sided CAS
 * word included. It shows `abd::AtomicRegister` on either plane. Run: `abd <iface> <udp|afxdp|rdma|auto>
 * <auto|message|onesided> <writers> <readers> <ops> name=ip [name=ip ...]`. Every node prints `DSM-READY ...`; a writer
 * or a reader prints `DSM-RESULT ...` and `DSM-PEERS ...`.
 */

// The <mode> word (`abd::parse_mode` in `abd_mode.h`). `onesided` forces the one-sided CAS-ABD plane. That plane needs
// an RDMA backend whose devices serve one-sided atomics, at most 32 members and values of at most 2 bytes. `auto`
// applies the same rules and falls back to the message plane. Under `onesided` an unfit cluster ends the run without
// a result line. `create_register` throws a library error, which `main` prints as the `fatal:` line with its code.
// The constructor of `AtomicRegister` throws `std::runtime_error` on the last two, printed as `fatal:` and the message.

namespace {

/** The positional words. */
enum Word : int { IFACE = 1, BACKEND = 2, MODE = 3, WRITERS = 4, READERS = 5, OPS = 6, PEERS = 7 };

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <auto|message|onesided> <writers> <readers> <ops> name=ip [name=ip ...]\n";

/** The command line, parsed and checked. */
struct Config {
  std::string iface;
  std::string backend_token;
  std::string mode_token;
  std::optional<commpass::backends::Kind> backend;
  std::optional<abd::Plane> mode;
  std::uint64_t writers{0};
  std::uint64_t readers{0};
  std::uint64_t ops{0};
  commpass::Commpass::RemoteNodesList peers;
};

/** Parses the six positionals and the peers, then checks their shape. Throws `examples::args::Usage` on a bad command
 * line. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
  config.backend_token = argv[BACKEND];
  config.mode_token = argv[MODE];
  config.backend = examples::args::parse_backend(config.backend_token);
  config.mode = abd::parse_mode(config.mode_token);
  config.writers = examples::args::parse_count(argv[WRITERS], "writers");
  config.readers = examples::args::parse_count(argv[READERS], "readers");
  config.ops = examples::args::parse_count(argv[OPS], "ops");
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, PEERS), 1);

  if (config.writers + config.readers > config.peers.size()) {
    throw examples::args::Usage("writers + readers must be within the " + std::to_string(config.peers.size())
                                + " peers");
  }
  if (config.ops == 0) {
    throw examples::args::Usage("ops must be >= 1");
  }
  return config;
}

/** The role letter of the DSM-READY line: a writer, a reader, or a passive replica. */
char role_letter(bool is_writer, bool is_reader) {
  if (is_writer) {
    return 'w';
  }
  return is_reader ? 'r' : 'p';
}

/** Prints and flushes the `DSM-RESULT` line of a writer or a reader: the run's shape, the rate and the percentiles of
 * its sorted samples. */
void print_result(commpass::Commpass &instance, const Config &config, const std::string &my_name, bool is_writer,
                  std::uint64_t fast_reads, const bench::Measured &measured) {
  std::cout << "DSM-RESULT role=" << (is_writer ? 'w' : 'r') << " node=" << my_name
            << " backend=" << config.backend_token << " mode=" << config.mode_token;
  if (instance.backend_kind() == commpass::backends::Kind::RDMA) {
    // The port's link layer: a table of RDMA rows names the fabric they ran on.
    std::cout << " fabric=" << (instance.local_system().interface().is_rdma_ethernet() ? "roce" : "infiniband");
  }
  std::cout << " ops=" << config.ops << " fast_reads=" << fast_reads;
  bench::print_rate(std::cout, config.ops, measured.seconds);
  bench::print_percentiles(std::cout, "", measured.latencies_us);

  // This process never exits on its own (it serves forever after the lines), so the harness only sees the line if it
  // is flushed here.
  std::cout << '\n' << std::flush;
}

/**
 * Prints and flushes the `DSM-PEERS` line: the replicas (every node is one) and how many of them read unreachable at
 * the end. A play that kills one replica mid-run reads the line and expects exactly one. A peer's failure is a state.
 * The first RDMA completion that named it dead sets it, or the message plane's give-up, unless a probe took it back.
 */
void print_peers(commpass::Commpass &instance) {
  std::size_t unreachable = 0;
  for (const auto &remote : instance.cluster().remotes()) {
    if (!remote.reachable()) {
      ++unreachable;
    }
  }
  std::cout << "DSM-PEERS replicas=" << instance.cluster().size() << " unreachable=" << unreachable << '\n'
            << std::flush;
}

}  // namespace

/** Parses the command line, calls `init`, creates the register and prints the `DSM-READY` line. The node's position in
 * the peer list gives its role. A writer or a reader runs the measured loop, prints its lines and keeps serving. Any
 * other node only serves. */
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
    commpass::Commpass instance =
        commpass::Commpass::init(config.iface, config.peers, commpass::Commpass::Options{.backend = config.backend});
    // Every node creates the register: the replica set is the whole cluster. The id is the name's hash. Creation order
    // is what fixes the one-sided plane's word index, so the order must match everywhere.
    auto reg = config.mode ? abd::AtomicRegister<std::uint16_t>(instance, "bench", *config.mode)
                           : abd::AtomicRegister<std::uint16_t>::with_auto(instance, "bench");

    // Roles come from the position in the peer list, which is identical on every node (it is the argv list the harness
    // passes to all of them).
    const std::string my_name = instance.local_system().name();
    std::size_t my_index = 0;
    try {
      my_index = examples::args::index_of(config.peers, my_name);
    } catch (const examples::args::Usage &) {
      std::cerr << my_name << ": not in the peer list\n";
      return 1;
    }
    const bool is_writer = my_index < config.writers;
    const bool is_reader = !is_writer && my_index < config.writers + config.readers;

    // Ready means discovered, the register created, about to serve or to load. The line is a record line, printed at
    // every log level, because the script that kills a replica mid-run times its kill from that replica's line. An
    // INFO line would not do. It is silent in a release build, so the script would wait for a line that never comes
    // and kill long after the load.
    std::cout << "DSM-READY node=" << my_name << " role=" << role_letter(is_writer, is_reader)
              << " backend=" << config.backend_token << " mode=" << config.mode_token << '\n'
              << std::flush;

    if (!is_writer && !is_reader) {
      instance.run();  // pure replica: serve forever (reaped by the harness)
    }

    std::this_thread::sleep_for(bench::PEER_SETTLE);  // let peers reach their loops
    bench::Measured measured = bench::single_register_loop(reg, is_writer, config.ops);
    // The loop keeps serving while the samples are sorted.
    bench::sort_served(measured.latencies_us, [&instance] { (void) instance.step(std::chrono::milliseconds(1)); });
    print_result(instance, config, my_name, is_writer, reg.fast_reads(), measured);
    print_peers(instance);

    // Keep serving as a passive replica until the harness reaps us: the nodes still measuring need this node's quorum
    // votes. `run()` dispatches the full routine chain (the engine's replica routine included) and issues no client
    // operations of its own. A loop of deadline-bounded reads would instead fire back-to-back ABD rounds at network
    // speed and contaminate their latencies.
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
