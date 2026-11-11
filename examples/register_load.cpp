#include "args.h"
#include "backends/backend.h"
#include "bench.h"
#include "commpass.h"
#include "fatal.h"
#include "runtime/registers/core.h"
#include "utils/error.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/*
 * register_load: the load benchmark of the raw register primitives (per-replica read / write / cas), the layer `abd`
 * builds its quorum algorithm on. In `abd` each operation is a fan-out over a quorum: it measures the algorithm. This
 * program concentrates many closed-loop clients on one serving replica. It measures the per-replica serving capacity,
 * which a quorum benchmark can never expose. Run: `register_load <iface> <udp|afxdp|rdma|auto> <message|onesided>
 * <read|write|cas> <one|self|spread> <clients> <ops> name=ip [name=ip ...]`. Each client prints
 * `LOAD-RESULT role=c ...`.
 */

// Every node creates the same register; the first `clients` peers of the peer list run the closed loop, every later
// peer is a pure server (`run()`). One operation is in flight per client at a time (the engine's contract), so
// `clients` is the offered concurrency and throughput saturates when the target replica does.
//
// Target policy is computed in rank space (`Register::self()` / `replicas()`), because a rank is the cluster-wide
// (IP, port) order and a peer-list position is not:
//
// - `one`: rank `replicas() - 1`, the highest (IP, port) in the cluster. The convention: give your server nodes the
//   highest IPs, so that the hammered replica is not itself a client. The play `ansible/commpass/load.yaml` guarantees
//   it: it builds the peer list in numeric IP order and slices the clients off the low end.
// - `self`: this node's own rank, the local fast path with no wire at all. It measures the engine's own cost and needs
//   no server: it is the only policy that runs on a single node.
// - `spread`: `(self() + 1 + index) % replicas()`, rotating per operation. It is the uniform-load control against
//   which `one` is the hot spot.
//
// `onesided` forces a `registers::Plane::ONE_SIDED` register, which needs an RDMA backend whose devices serve
// one-sided atomics. `create_register` throws a library error otherwise. `main` prints it as the `fatal:` line and
// exits with 1, without a result line. The value type is `std::uint64_t`, exactly the one-sided word, so the same
// binary is comparable across both planes.

namespace {

/** Which primitive the closed loop issues. */
enum class Op : std::uint8_t { READ, WRITE, CAS };

/** Which replica each operation names: the three policies described above. */
enum class Target : std::uint8_t { ONE, SELF, SPREAD };

/** The positional words. */
enum Word : int { IFACE = 1, BACKEND = 2, MODE = 3, OP = 4, TARGET = 5, CLIENTS = 6, OPS = 7, PEERS = 8 };

/** The usage text, printed after the program's name. */
constexpr std::string_view USAGE =
    " <iface> <udp|afxdp|rdma|auto> <message|onesided> <read|write|cas> <one|self|spread> <clients> <ops> name=ip [name=ip ...]\n";

/**
 * Parses the <mode> word into the library's plane. The two CAS-ABD programs share `abd::parse_mode`, and this parser
 * differs from it: it takes no `auto`. This benchmark measures the serving cost of one plane, and a silent fallback
 * would label message-plane numbers `onesided`. Throws `examples::args::Usage` on another word.
 */
commpass::registers::Plane parse_mode(std::string_view word) {
  if (word == "message") {
    return commpass::registers::Plane::MESSAGE;
  }
  if (word == "onesided") {
    return commpass::registers::Plane::ONE_SIDED;
  }
  throw examples::args::Usage("mode must be message|onesided");
}

/** Parses `read|write|cas` into a primitive. Throws `examples::args::Usage` on another word. */
Op parse_op(std::string_view word) {
  if (word == "read") {
    return Op::READ;
  }
  if (word == "write") {
    return Op::WRITE;
  }
  if (word == "cas") {
    return Op::CAS;
  }
  throw examples::args::Usage("op must be read|write|cas");
}

/** Parses `one|self|spread` into a target policy. Throws `examples::args::Usage` on another word. */
Target parse_target(std::string_view word) {
  if (word == "one") {
    return Target::ONE;
  }
  if (word == "self") {
    return Target::SELF;
  }
  if (word == "spread") {
    return Target::SPREAD;
  }
  throw examples::args::Usage("target must be one|self|spread");
}

/** The command line, parsed and checked. */
struct Config {
  std::string iface;
  std::string backend_token;
  std::string mode_token;
  std::string op_token;
  std::string target_token;
  std::optional<commpass::backends::Kind> backend;
  commpass::registers::Plane mode{commpass::registers::Plane::MESSAGE};
  Op op{Op::READ};
  Target target{Target::ONE};
  std::uint64_t clients{0};
  std::uint64_t ops{0};
  commpass::Commpass::RemoteNodesList peers;
};

/** Parses the seven positionals and the peers, then checks their shape. Throws `examples::args::Usage` on a bad
 * word. */
Config parse(int argc, char **argv) {
  if (argc < PEERS + 1) {
    throw examples::args::Usage("missing words");
  }

  Config config;
  config.iface = argv[IFACE];
  config.backend_token = argv[BACKEND];
  config.mode_token = argv[MODE];
  config.op_token = argv[OP];
  config.target_token = argv[TARGET];

  config.backend = examples::args::parse_backend(config.backend_token);
  config.mode = parse_mode(config.mode_token);
  config.op = parse_op(config.op_token);
  config.target = parse_target(config.target_token);
  config.clients = examples::args::parse_count(argv[CLIENTS], "clients");
  config.ops = examples::args::parse_count(argv[OPS], "ops");
  config.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, PEERS), 1);

  if (config.clients < 1 || config.clients > config.peers.size()) {
    throw examples::args::Usage("clients must be between 1 and the " + std::to_string(config.peers.size()) + " peers");
  }
  // `one` hammers the highest rank, so it needs a node that is not a client: a client serving its own hot spot would
  // perturb exactly the measurement.
  if (config.target == Target::ONE && config.clients == config.peers.size()) {
    throw examples::args::Usage("target=one needs at least one non-client peer to hammer");
  }
  if (config.ops == 0) {
    throw examples::args::Usage("ops must be >= 1");
  }
  return config;
}

/** The replica operation `index` names under the target policy: the highest rank, this node's own, or the next around
 * the ring. */
std::size_t target_rank(Target target, std::size_t self, std::size_t replicas, std::uint64_t index) {
  switch (target) {
    case Target::SELF: return self;
    case Target::SPREAD: return (self + 1 + static_cast<std::size_t>(index)) % replicas;
    case Target::ONE: break;
  }
  return replicas - 1;
}

/** The closed loop's outcome: the latencies, the seconds, and how many of the CASes swapped. */
struct Measured {
  std::vector<double> latencies_us;  ///< in microseconds; in operation order until the caller sorts them
  double seconds{0.0};
  std::uint64_t swapped{0};
};

/**
 * Runs the closed loop: `ops` primitives one after the other, each on the replica the target policy names, each latency
 * sampled around the primitive alone. A CAS is a real CAS loop: the primitive reports the bytes it saw, equal to
 * `expected` iff it swapped. A lost race re-seeds `expected` and the next attempt is against fresh state. Under
 * several clients this is the honest mixed swap/fail serving cost, not a rigged all-hit or all-miss one.
 */
Measured closed_loop(commpass::registers::Register<std::uint64_t> &reg, const Config &config) {
  const std::size_t replicas = reg.replicas();
  const std::size_t self = reg.self();
  Measured measured;
  measured.latencies_us.reserve(config.ops);
  std::uint64_t value = 0;     // write: the payload counter
  std::uint64_t expected = 0;  // cas: the last value this client observed

  const auto start = std::chrono::steady_clock::now();
  for (std::uint64_t index = 0; index < config.ops; ++index) {
    const std::size_t rank = target_rank(config.target, self, replicas, index);
    const auto before = std::chrono::steady_clock::now();
    switch (config.op) {
      case Op::READ: (void) reg.read(rank); break;
      case Op::WRITE: reg.write(rank, value++); break;
      case Op::CAS: {
        const auto seen = reg.cas(rank, expected, expected + 1);
        const bool hit = seen == expected;
        measured.swapped += hit ? 1 : 0;
        expected = hit ? expected + 1 : seen;
        break;
      }
    }
    const auto after = std::chrono::steady_clock::now();
    measured.latencies_us.push_back(std::chrono::duration<double, std::micro>(after - before).count());
  }
  measured.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

  // Unsorted: the caller sorts them with `bench::sort_served`, its loop stepping meanwhile.
  return measured;
}

}  // namespace

/** Parses the command line, calls `init` and creates the register. A server then only serves. A client runs its closed
 * loop, prints its `LOAD-RESULT` line and keeps serving. */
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
    // Every node creates the register: the replica set is the whole cluster. The id is the name's hash, so the name
    // must match everywhere.
    auto reg = instance.create_register<std::uint64_t>("load", {.plane = config.mode});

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

    if (my_index >= config.clients) {
      instance.run();  // pure server: serve forever (reaped by the harness)
    }

    std::this_thread::sleep_for(bench::PEER_SETTLE);  // let peers reach their loops
    Measured measured = closed_loop(reg, config);
    // The loop keeps serving while the samples are sorted.
    bench::sort_served(measured.latencies_us, [&instance] { (void) instance.step(std::chrono::milliseconds(1)); });

    std::cout << "LOAD-RESULT role=c node=" << my_name << " backend=" << config.backend_token
              << " mode=" << config.mode_token << " op=" << config.op_token << " target=" << config.target_token
              << " ops=" << config.ops << " swapped=" << measured.swapped;
    bench::print_rate(std::cout, config.ops, measured.seconds);
    bench::print_percentiles(std::cout, "", measured.latencies_us);
    // This process never exits on its own (it serves forever below), so the harness only sees the line if it is flushed
    // here.
    std::cout << '\n' << std::flush;

    // Keep serving until the harness reaps us. The clients still measuring may name this node: target=spread does, and
    // target=one does when this node holds the highest rank. A client that vanished mid-run would turn their operations
    // into unanswered retransmits. `run()` dispatches the full routine chain, the engine's replica routine included,
    // and issues no client operations of its own.
    instance.run();
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
