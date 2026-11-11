// ABD-C: the paper's linearizable register benchmark on the current API. Every node is a replica of one register
// built on commpass's raw register primitives (c_abd.h, the protocol); the first W peers write, the next R read, the
// rest only serve. The value type is uint16_t so the same binary runs on both planes. The record line is the full
// example's `DSM-RESULT` without its `fabric` field (docs/internal/reference/records.md). The register play runs this
// binary too.
//
//   c_abd <iface> <udp|afxdp|rdma|auto> <auto|message|onesided> <writers> <readers> <ops> name=ip [name=ip ...]

#include "c_abd.h"

#include "args.h"
#include "commpass.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {
/** Parses the <mode> word into a plane. `onesided` forces the one-sided plane, which needs an RDMA backend serving
 * one-sided atomics, at most 32 members and values of at most 2 bytes. The register's constructor throws on anything
 * else. `auto` (nothing) applies the same rules and falls back to the message plane. Throws `examples::args::Usage`
 * on another word. The full examples share `abd::parse_mode`. This program keeps its own copy: what is ABD in a clean
 * program lives in its two files, and only the command-line helpers come from a shared header. */
std::optional<cabd::Plane> parse_mode(const std::string &word) {
  if (word == "message") {
    return cabd::Plane::MESSAGE;
  }
  if (word == "onesided") {
    return cabd::Plane::ONE_SIDED;
  }
  if (word == "auto") {
    return std::nullopt;
  }
  throw examples::args::Usage("mode must be auto|message|onesided");
}

/** A percentile of sorted samples. */
double percentile(const std::vector<double> &sorted_us, double fraction) {
  if (sorted_us.empty()) {
    return 0.0;
  }
  return sorted_us[static_cast<std::size_t>(fraction * static_cast<double>(sorted_us.size() - 1))];
}

// The fewest words: the program, the six below, one peer.
constexpr int MIN_ARGS = 8;

// The places of the words in `argv`.
constexpr int IFACE_ARGUMENT = 1;
constexpr int BACKEND_ARGUMENT = 2;
constexpr int MODE_ARGUMENT = 3;
constexpr int WRITERS_ARGUMENT = 4;
constexpr int READERS_ARGUMENT = 5;
constexpr int OPS_ARGUMENT = 6;
constexpr int FIRST_PEER_ARGUMENT = 7;

// The percentiles of the record line, as fractions.
constexpr double P50 = 0.50;
constexpr double P99 = 0.99;
constexpr double P999 = 0.999;
}  // namespace

/** Parses the command line, calls `init` and creates the register. The node's position in the peer list gives its
 * role. A writer or a reader runs the measured loop, prints its result line and keeps serving. Any other node only
 * serves. */
int main(int argc, char **argv) {
  examples::args::register_example_backends();
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);  // the record line reaches the harness as soon as it is printed

  // The command line.
  if (argc < MIN_ARGS) {
    std::cerr
        << "usage: " << argv[0]
        << " <iface> <udp|afxdp|rdma|auto> <auto|message|onesided> <writers> <readers> <ops> name=ip [name=ip ...]\n";
    return 1;
  }

  std::optional<commpass::backends::Kind> backend;
  std::optional<cabd::Plane> mode;
  std::uint64_t writers = 0;
  std::uint64_t readers = 0;
  std::uint64_t ops = 0;
  commpass::Commpass::RemoteNodesList peers;
  try {
    backend = examples::args::parse_backend(argv[BACKEND_ARGUMENT]);
    mode = parse_mode(argv[MODE_ARGUMENT]);
    writers = examples::args::parse_count(argv[WRITERS_ARGUMENT], "writers");
    readers = examples::args::parse_count(argv[READERS_ARGUMENT], "readers");
    ops = examples::args::parse_count(argv[OPS_ARGUMENT], "ops", 1);
    peers = examples::args::parse_peers(examples::args::words_from(argc, argv, FIRST_PEER_ARGUMENT), 1);
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  if (writers + readers > peers.size()) {
    std::cerr << "writers + readers must be within the " << peers.size() << " peers\n";
    return 1;
  }

  commpass::Commpass instance =
      commpass::Commpass::init(argv[IFACE_ARGUMENT], peers, commpass::Commpass::Options{.backend = backend});
  // Every node creates the register: the replica set is the whole cluster. The id is the name's hash; creation order
  // fixes the one-sided plane's word index, so it must match everywhere.
  auto reg = mode ? cabd::AtomicRegister<std::uint16_t>(instance, "bench", *mode)
                  : cabd::AtomicRegister<std::uint16_t>::with_auto(instance, "bench");

  // Roles come from the position in the peer list, identical on every node (the argv the harness passes to all).
  const std::string my_name = instance.local_system().name();
  const std::size_t my_index = examples::args::index_of(peers, my_name);
  const bool is_writer = my_index < writers;
  const bool is_reader = !is_writer && my_index < writers + readers;
  if (!is_writer && !is_reader) {
    // A pure replica serves until the harness reaps it: nothing calls `stop()`, so `run()` does not return.
    instance.run();
    return 0;  // not reached
  }

  // The measured loop: `ops` writes or reads, each timed on its own.
  std::this_thread::sleep_for(std::chrono::seconds(2));  // let the peers reach their loops
  std::vector<double> latencies_us;
  latencies_us.reserve(ops);
  const auto started_at = std::chrono::steady_clock::now();
  for (std::uint64_t i = 0; i < ops; ++i) {
    const auto began = std::chrono::steady_clock::now();
    if (is_writer) {
      reg.write(static_cast<std::uint16_t>(i));
    } else {
      (void) reg.read();
    }
    latencies_us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count());
  }
  const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_at).count();

  std::ranges::sort(latencies_us);
  std::cout << "DSM-RESULT role=" << (is_writer ? 'w' : 'r') << " node=" << my_name
            << " backend=" << argv[BACKEND_ARGUMENT] << " mode=" << argv[MODE_ARGUMENT] << " ops=" << ops
            << " fast_reads=" << reg.fast_reads() << std::fixed << std::setprecision(0)
            << " thr_ops_s=" << (static_cast<double>(ops) / seconds) << std::setprecision(2)
            << " p50_us=" << percentile(latencies_us, P50) << " p99_us=" << percentile(latencies_us, P99)
            << " p999_us=" << percentile(latencies_us, P999) << '\n';

  // Serve on as a passive replica until the harness reaps us: the nodes still measuring need this node's quorum votes.
  // Nothing calls `stop()`, so `run()` does not return.
  instance.run();
  return 0;  // not reached
}
