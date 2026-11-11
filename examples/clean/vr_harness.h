#pragma once
// Benchmark scaffolding of the clean VR program (examples/clean/c_vr.cpp): the command line (through the examples'
// shared parser), the closed-loop client's watchdog and statistics, and the result line. None of it is protocol
// logic; the paper's lines-of-code table counted this header apart from the protocol file. This is the paper's header
// (analysis/loc/programs/vr_harness.h) on the current API.

#include "args.h"
#include "commpass.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace cvrh {

/** The command line, parsed: `<iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...` */
struct Args {
  std::string iface;
  std::optional<commpass::backends::Kind> backend;
  std::uint64_t requests{};
  std::uint32_t load{};
  std::uint32_t retransmit_ms{};
  std::size_t replicas{};
  commpass::Commpass::RemoteNodesList peers;
  std::uint32_t client_nodes{};
};

/** The positions of the arguments on the command line. */
inline constexpr int IFACE_ARGUMENT = 1;
inline constexpr int BACKEND_ARGUMENT = 2;
inline constexpr int REQUESTS_ARGUMENT = 3;
inline constexpr int LOAD_ARGUMENT = 4;
inline constexpr int RETRANSMIT_ARGUMENT = 5;
inline constexpr int REPLICAS_ARGUMENT = 6;
inline constexpr int FIRST_PEER_ARGUMENT = 7;

/** The fewest replicas: a group of three survives one failure. */
inline constexpr std::uint64_t MIN_REPLICAS = 3;

/** The watchdog's two intervals. */
inline constexpr auto STALL_LIMIT = std::chrono::seconds(600);       // it ends a run that takes longer than this
inline constexpr auto STALL_CHECK = std::chrono::milliseconds(200);  // its period

/** The percentiles of the result line, as fractions. */
inline constexpr double P50 = 0.50;
inline constexpr double P99 = 0.99;
inline constexpr double P999 = 0.999;

/** Parses and checks the command line, or exits with a message. `max_clients` caps the logical clients of the run: the
 * client nodes times `load`. */
inline Args parse_args(int argc, char **argv, std::size_t max_clients) {
  if (argc <= FIRST_PEER_ARGUMENT) {  // no peer at all: the usage line
    std::cerr
        << "usage: " << argv[0]
        << " <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip name=ip ... (the first <replicas> peers are replicas, every later peer is a client node)\n";
    std::exit(1);
  }

  Args args;
  try {
    args.iface = argv[IFACE_ARGUMENT];
    args.backend = examples::args::parse_backend(argv[BACKEND_ARGUMENT]);
    args.requests = examples::args::parse_count(argv[REQUESTS_ARGUMENT], "requests", 1);
    args.load = static_cast<std::uint32_t>(examples::args::parse_count(argv[LOAD_ARGUMENT], "load", 1));
    args.retransmit_ms =
        static_cast<std::uint32_t>(examples::args::parse_count(argv[RETRANSMIT_ARGUMENT], "retransmit_ms", 1));
    args.replicas = examples::args::parse_count(argv[REPLICAS_ARGUMENT], "replicas", MIN_REPLICAS);
    args.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, FIRST_PEER_ARGUMENT), 4);
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << '\n';
    std::exit(1);
  }

  if (args.replicas % 2 == 0 || args.peers.size() < args.replicas + 1) {
    std::cerr << "replicas must be odd and the peers the replicas plus >= 1 client node\n";
    std::exit(1);
  }

  args.client_nodes = static_cast<std::uint32_t>(args.peers.size() - args.replicas);
  if (static_cast<std::size_t>(args.client_nodes) * args.load > max_clients) {
    std::cerr << "clients x load must be at most " << max_clients << '\n';
    std::exit(1);
  }
  return args;
}

/** Builds the instance's options: the backend, plus the AFXDP_UMEM_FRAMES benchmark knob. */
inline commpass::Commpass::Options options(const Args &args) {
  commpass::Commpass::Options result{.backend = args.backend};
  if (const char *env = std::getenv("AFXDP_UMEM_FRAMES")) {
    try {
      result.afxdp_umem_frames = std::stoi(env);
    } catch (const std::exception &) {
      std::cerr << "AFXDP_UMEM_FRAMES must be a number, got: " << env << '\n';
      std::exit(1);
    }
  }
  return result;
}

/** Returns this node's position in the peer list, or exits when the node is not in it. */
inline std::size_t my_index(commpass::Commpass &instance, const commpass::Commpass::RemoteNodesList &peers) {
  try {
    return examples::args::index_of(peers, instance.local_system().name());
  } catch (const examples::args::Usage &) {
    std::cerr << instance.local_system().name() << ": not in the peer list\n";
    std::exit(1);
  }
}

/** Starts the watchdog thread. It ends the process with status 2 when the closed loop has not completed `requests`
 * within `STALL_LIMIT` of the thread's start. The limit is there for a loop that stalled. */
inline std::thread watchdog(const std::atomic<std::uint64_t> &completed, std::uint64_t requests) {
  return std::thread([&completed, requests] {
    const auto start = std::chrono::steady_clock::now();
    while (completed.load(std::memory_order_relaxed) < requests) {
      if (std::chrono::steady_clock::now() - start > STALL_LIMIT) {
        std::cerr << "VR-CLIENT-TIMEOUT: completed " << completed.load() << "/" << requests << "\n";
        std::_Exit(2);
      }
      std::this_thread::sleep_for(STALL_CHECK);
    }
  });
}

/** The percentiles, the maximum and the mean of the round trips after a warm-up prefix, in microseconds, and their
 * count. */
struct LatencyStats {
  double p50, p99, p999, max, mean;
  std::size_t count;
};

/** Drops the warm-up prefix (`warmup_fraction` of the round trips), then computes the statistics over a sorted copy. */
inline LatencyStats summarize(std::vector<double> rtts, double warmup_fraction) {
  LatencyStats stats{};
  if (rtts.empty()) {
    return stats;
  }

  const std::size_t drop =
      std::min(rtts.size(), static_cast<std::size_t>(static_cast<double>(rtts.size()) * warmup_fraction));
  rtts.erase(rtts.begin(), rtts.begin() + static_cast<std::ptrdiff_t>(drop));
  if (rtts.empty()) {
    return stats;
  }

  std::ranges::sort(rtts);
  const auto percentile = [&](double fraction) {
    return rtts[std::min(rtts.size() - 1, static_cast<std::size_t>(fraction * static_cast<double>(rtts.size() - 1)))];
  };
  double sum = 0;
  for (const double rtt : rtts) {
    sum += rtt;
  }

  stats.p50 = percentile(P50);
  stats.p99 = percentile(P99);
  stats.p999 = percentile(P999);
  stats.max = rtts.back();
  stats.mean = sum / static_cast<double>(rtts.size());
  stats.count = rtts.size();
  return stats;
}

/** Prints the `VR-RESULT` record line. */
inline void print_result(commpass::backends::Kind backend, const Args &args, std::uint32_t client_node, double seconds,
                         const std::vector<double> &rtts) {
  const LatencyStats stats = summarize(rtts, 0.1);
  std::cout << "VR-RESULT backend=" << commpass::backends::to_string(backend) << " requests=" << args.requests
            << " load=" << args.load << " client_node=" << client_node << " clients=" << args.client_nodes
            << " retransmit_ms=" << args.retransmit_ms
            << " throughput_ops=" << (static_cast<double>(args.requests) / seconds) << " p50_us=" << stats.p50
            << " p99_us=" << stats.p99 << " p999_us=" << stats.p999 << " max_us=" << stats.max
            << " mean_us=" << stats.mean << '\n';
}

}  // namespace cvrh
