// ABD-C: the paper's linearizable register benchmark. Every node is a replica
// of one register built on commpass's raw register primitives (c_abd.h, the
// protocol); the first W peers write, the next R read, the rest only serve.
// The value type is uint16_t so the same binary runs on both planes.
// Usage:
//   abd <iface> <udp|afxdp|rdma|auto> <auto|message|onesided>
//       <writers> <readers> <ops> name=ip [name=ip ...]
#include "c_abd.h"
#include "commpass.h"
#include "net/backends/method.h"
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

std::optional<commpass::net::CommunicationMethod> parse_backend(const std::string &s) {
  using commpass::net::CommunicationMethod;
  if (s == "udp") return CommunicationMethod::UDP;
  if (s == "afxdp") return CommunicationMethod::AFXDP;
  if (s == "rdma") return CommunicationMethod::RDMA;
  if (s == "auto") return std::nullopt;
  throw std::runtime_error("backend must be udp|afxdp|rdma|auto");
}

// `onesided` forces the one-sided CAS-ABD plane, which needs an RDMA backend
// whose devices serve one-sided atomics, at most 32 members and at most
// 2-byte values -- AtomicRegister's constructor rejects the last two and
// create_register the rest, and the throw is uncaught here, so the run aborts
// and simply prints no result line. `auto` (a nullopt plane) applies the same
// rules but falls back to the message plane instead.
std::optional<abd::Plane> parse_mode(const std::string &s) {
  if (s == "message") return abd::Plane::MESSAGE;
  if (s == "onesided") return abd::Plane::ONE_SIDED;
  if (s == "auto") return std::nullopt;
  throw std::runtime_error("mode must be auto|message|onesided");
}

double percentile(const std::vector<double> &sorted_us, double p) {
  if (sorted_us.empty()) return 0.0;
  const auto idx = static_cast<std::size_t>(p * static_cast<double>(sorted_us.size() - 1));
  return sorted_us[idx];
}

}// namespace

// Single-file example: role dispatch (writer/reader/replica) lives in main by
// design, so it exceeds the default function-size threshold.
// NOLINTNEXTLINE(readability-function-size)
int main(int argc, char **argv) {
  if (argc < 8) {
    std::cerr << "usage: " << argv[0]
              << " <iface> <udp|afxdp|rdma|auto> <auto|message|onesided>"
                 " <writers> <readers> <ops> name=ip [name=ip ...]\n";
    return 1;
  }
  const std::string iface = argv[1];
  const std::string backend_token = argv[2];
  const std::string mode_token = argv[3];
  const std::optional<commpass::net::CommunicationMethod> method = parse_backend(backend_token);
  const std::optional<abd::Plane> mode = parse_mode(mode_token);
  const long writers = std::stol(argv[4]);
  const long readers = std::stol(argv[5]);
  const long ops = std::stol(argv[6]);

  commpass::Commpass::RemoteNodesList peers;
  for (int i = 7; i < argc; ++i) {
    const std::string a = argv[i];
    const auto eq = a.find('=');
    if (eq == std::string::npos) {
      std::cerr << "peer must be name=ip: " << a << '\n';
      return 1;
    }
    peers.emplace_back(a.substr(0, eq), a.substr(eq + 1));
  }
  if (writers < 0 || readers < 0 || writers + readers > static_cast<long>(peers.size())) {
    std::cerr << "writers + readers must be within the " << peers.size() << " peers\n";
    return 1;
  }
  if (ops <= 0) {
    std::cerr << "ops must be >= 1\n";
    return 1;
  }

  commpass::Commpass instance =
      commpass::Commpass::init(iface, peers,
                               commpass::Commpass::Options{.communication_method = method});
  // Every node creates the register: the replica set is the whole cluster,
  // and creation order defines the register id, so it must match everywhere.
  auto reg = mode ? abd::AtomicRegister<std::uint16_t>(instance, "bench", *mode)
                  : abd::AtomicRegister<std::uint16_t>::with_auto(instance, "bench");

  // Roles come from the position in the peer list, which is identical on
  // every node (it is the argv list the harness passes to all of them).
  const std::string me = instance.local_system().name();
  long my_index = -1;
  for (std::size_t i = 0; i < peers.size(); ++i)
    if (peers[i].first == me) my_index = static_cast<long>(i);
  if (my_index < 0) {
    std::cerr << me << ": not in the peer list\n";
    return 1;
  }
  const bool is_writer = my_index < writers;
  const bool is_reader = my_index >= writers && my_index < writers + readers;

  if (!is_writer && !is_reader) {
    instance.run();// pure replica: serve forever (reaped by the harness)
  }

  std::this_thread::sleep_for(std::chrono::seconds(2));// let peers reach their loops

  std::vector<double> lat_us;
  lat_us.reserve(static_cast<std::size_t>(ops));
  const auto t0 = std::chrono::steady_clock::now();
  for (long i = 0; i < ops; ++i) {
    const auto s = std::chrono::steady_clock::now();
    if (is_writer) {
      reg.write(static_cast<std::uint16_t>(i));
    } else {
      (void) reg.read();
    }
    const auto e = std::chrono::steady_clock::now();
    lat_us.push_back(std::chrono::duration<double, std::micro>(e - s).count());
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

  std::ranges::sort(lat_us);
  std::cout << "DSM-RESULT role=" << (is_writer ? 'w' : 'r') << " node=" << me
            << " backend=" << backend_token << " mode=" << mode_token << " ops=" << ops
            << " fast_reads=" << reg.fast_reads() << std::fixed << std::setprecision(0)
            << " thr_ops_s=" << (static_cast<double>(ops) / secs) << std::setprecision(2)
            << " p50_us=" << percentile(lat_us, 0.50) << " p99_us=" << percentile(lat_us, 0.99)
            << " p999_us=" << percentile(lat_us, 0.999) << '\n'
            // This process never exits on its own (it serves forever below),
            // so the harness only sees the line if it is flushed here.
            << std::flush;

  // Keep serving as a PASSIVE replica until the harness reaps us -- the nodes
  // still measuring need this node's quorum votes. run() dispatches the full
  // action chain (the engine's replica action included) and issues no client
  // operations of its own: a loop of deadline-bounded reads would instead fire
  // back-to-back ABD rounds at network speed and contaminate their latencies.
  instance.run();
}
