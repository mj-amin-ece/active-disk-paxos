#include "abd_onesided_core.h"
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
#include <string>
#include <string_view>
#include <thread>

/*
 * abd_onesided: the register benchmark on the one-sided plane only. Every node is a replica, the first <writers>
 * peers write, the next <readers> read, the rest only serve. It runs the same load as `abd` and prints its
 * `DSM-RESULT` line without the `fabric` field. The command line has no <backend> and no <mode> word: the plane exists
 * on RDMA alone, so the binary asks for `Kind::RDMA`. The algorithm is from `abd_onesided_core.h`. It shows
 * `abd_onesided::AtomicRegister`. Run: `abd_onesided <iface> <writers> <readers> <ops> name=ip [name=ip ...]`. A
 * writer or a reader prints `DSM-RESULT ... backend=rdma mode=onesided ...`.
 */

// The plane's other requirements: devices serving one-sided atomics, at most 32 members, at most 2-byte values. An
// unfit cluster ends the run without a result line. `create_register` throws a library error, which `main` prints as
// the `fatal:` line with its code. The constructor of `abd_onesided::AtomicRegister` throws `std::runtime_error` on
// the last two, printed as `fatal:` and the message. The value type is uint16_t, which is also the plane's cap.

namespace {

/** The positional words. */
enum Word : int { IFACE = 1, WRITERS = 2, READERS = 3, OPS = 4, PEERS = 5 };

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE = " <iface> <writers> <readers> <ops> name=ip [name=ip ...]\n";

/** The command line, parsed and checked. */
struct Config {
  std::string iface;
  std::uint64_t writers{0};
  std::uint64_t readers{0};
  std::uint64_t ops{0};
  commpass::Commpass::RemoteNodesList peers;
};

/** Parses the four positionals and the peers, then checks their shape. Throws `examples::args::Usage` on a bad command
 * line. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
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

}  // namespace

/** Parses the command line, calls `init` over RDMA and creates the register. The node's position in the peer list
 * gives its role. A writer or a reader runs the measured loop, prints its result line and keeps serving. Any other node
 * only serves. */
int main(int argc, char **argv) {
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
    // The plane is RDMA-only, so the backend is not a choice this binary offers.
    commpass::Commpass instance = commpass::Commpass::init(
        config.iface, config.peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::RDMA});
    // Every node creates the register: the replica set is the whole cluster. The id is the name's hash. Creation order
    // is what fixes the one-sided word index, so the order must match everywhere.
    abd_onesided::AtomicRegister<std::uint16_t> reg(instance, "bench");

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

    if (!is_writer && !is_reader) {
      instance.run();  // pure replica: serve forever (reaped by the harness)
    }

    std::this_thread::sleep_for(bench::PEER_SETTLE);  // let peers reach their loops
    bench::Measured measured = bench::single_register_loop(reg, is_writer, config.ops);
    // The loop keeps serving while the samples are sorted.
    bench::sort_served(measured.latencies_us, [&instance] { (void) instance.step(std::chrono::milliseconds(1)); });

    std::cout << "DSM-RESULT role=" << (is_writer ? 'w' : 'r') << " node=" << my_name << " backend=rdma"
              << " mode=onesided"
              << " ops=" << config.ops << " fast_reads=" << reg.fast_reads();
    bench::print_rate(std::cout, config.ops, measured.seconds);
    bench::print_percentiles(std::cout, "", measured.latencies_us);
    // This process never exits on its own (it serves forever below), so the harness only sees the line if it is flushed
    // here.
    std::cout << '\n' << std::flush;

    // Keep serving as a passive replica until the harness reaps us: the nodes still measuring need this node's quorum
    // votes. The one-sided plane needs nothing from this CPU to serve reads and CASes, but `run()` is still what keeps
    // the process (and its registered memory) alive.
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
