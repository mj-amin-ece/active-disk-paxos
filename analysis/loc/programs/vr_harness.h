#pragma once
// Benchmark scaffolding of the clean VR example (examples/clean/vr): the
// command line, the closed-loop client's watchdog and statistics, and the
// result line. None of it is protocol logic; the paper's lines-of-code table
// counts this header apart from the protocol file.
#include "commpass.h"
#include "net/backends/method.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace vrh {

/** `<iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...` */
struct Args {
  std::string iface;
  std::optional<commpass::net::CommunicationMethod> method;
  std::uint64_t requests{};
  std::uint32_t load{};
  std::uint32_t retransmit_ms{};
  std::size_t replicas{};
  commpass::Commpass::RemoteNodesList peers;
  std::uint32_t client_nodes{};
};

inline std::optional<commpass::net::CommunicationMethod> parse_backend(const std::string &s) {
  using commpass::net::CommunicationMethod;
  if (s == "udp") return CommunicationMethod::UDP;
  if (s == "afxdp") return CommunicationMethod::AFXDP;
  if (s == "rdma") return CommunicationMethod::RDMA;
  if (s == "auto") return std::nullopt;
  throw std::runtime_error("backend must be udp|afxdp|rdma|auto");
}

/** Parses and checks the command line, or exits with a message. */
inline Args parse_args(int argc, char **argv, std::size_t max_clients, std::size_t max_backups) {
  if (argc < 8) {
    std::cerr << "usage: " << argv[0]
              << " <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip name=ip ..."
                 " (the first <replicas> peers are replicas, every later peer is a client node)\n";
    std::exit(1);
  }
  Args a;
  a.iface = argv[1];
  a.method = parse_backend(argv[2]);
  a.requests = std::stoull(argv[3]);
  a.load = static_cast<std::uint32_t>(std::stoul(argv[4]));
  a.retransmit_ms = static_cast<std::uint32_t>(std::stoul(argv[5]));
  a.replicas = std::stoul(argv[6]);
  for (int i = 7; i < argc; ++i) {
    const std::string p = argv[i];
    const auto eq = p.find('=');
    if (eq == std::string::npos) {
      std::cerr << "peer must be name=ip: " << p << '\n';
      std::exit(1);
    }
    a.peers.emplace_back(p.substr(0, eq), p.substr(eq + 1));
  }
  const std::size_t N = a.peers.size();
  if (a.replicas < 3 || a.replicas % 2 == 0) {
    std::cerr << "replicas must be odd and >= 3 (got " << a.replicas << ")\n";
    std::exit(1);
  }
  if (N < a.replicas + 1) {
    std::cerr << "need the " << a.replicas << " replicas plus >=1 client peer (got " << N << " peers)\n";
    std::exit(1);
  }
  a.client_nodes = static_cast<std::uint32_t>(N - a.replicas);
  if (a.load == 0 || static_cast<std::size_t>(a.client_nodes) * a.load > max_clients) {
    std::cerr << "clients x load must be 1.." << max_clients << " (got " << a.client_nodes << " x " << a.load << ")\n";
    std::exit(1);
  }
  if (a.replicas - 1 > max_backups) {
    std::cerr << "too many backups (" << (a.replicas - 1) << " > " << max_backups << ")\n";
    std::exit(1);
  }
  if (a.requests > UINT32_MAX) {
    std::cerr << "requests must fit in uint32 (<= " << UINT32_MAX << ")\n";
    std::exit(1);
  }
  return a;
}

/** The framework options, plus the AFXDP_UMEM_FRAMES benchmark knob. */
inline commpass::Commpass::Options options(const Args &a) {
  commpass::Commpass::Options o{.communication_method = a.method};
  if (const char *env = std::getenv("AFXDP_UMEM_FRAMES")) o.afxdp_umem_frames = std::atoi(env);
  return o;
}

/** This node's position in the peer list, or exit. */
inline std::size_t my_index(commpass::Commpass &instance, const commpass::Commpass::RemoteNodesList &peers) {
  const std::string me = instance.local_system().name();
  for (std::size_t i = 0; i < peers.size(); ++i) {
    if (peers[i].first == me) return i;
  }
  std::cerr << me << ": not in the peer list\n";
  std::exit(1);
}

/** Aborts the run if the closed loop stalls for ten minutes (a harness bug net). */
inline std::thread watchdog(const std::atomic<std::uint64_t> &completed, std::uint64_t requests) {
  return std::thread([&completed, requests] {
    const auto start = std::chrono::steady_clock::now();
    while (completed.load(std::memory_order_relaxed) < requests) {
      if (std::chrono::steady_clock::now() - start > std::chrono::seconds(600)) {
        std::cerr << "VR-CLIENT-TIMEOUT: completed " << completed.load() << "/" << requests << "\n";
        std::_Exit(2);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  });
}

struct LatencyStats {
  double p50, p99, p999, max, mean;
  std::size_t count;
};

/** Drops a warm-up prefix, then computes percentiles over a copy. */
inline LatencyStats summarize(std::vector<double> rtts, double warmup_frac) {
  LatencyStats st{};
  if (rtts.empty()) return st;
  const std::size_t drop = std::min(rtts.size(), static_cast<std::size_t>(static_cast<double>(rtts.size()) * warmup_frac));
  rtts.erase(rtts.begin(), rtts.begin() + static_cast<std::ptrdiff_t>(drop));
  if (rtts.empty()) return st;
  std::ranges::sort(rtts);
  const auto pct = [&](double q) { return rtts[std::min(rtts.size() - 1, static_cast<std::size_t>(q * static_cast<double>(rtts.size() - 1)))]; };
  double sum = 0;
  for (double v : rtts) sum += v;
  st.p50 = pct(0.50);
  st.p99 = pct(0.99);
  st.p999 = pct(0.999);
  st.max = rtts.back();
  st.mean = sum / static_cast<double>(rtts.size());
  st.count = rtts.size();
  return st;
}

inline void print_result(commpass::net::CommunicationMethod protocol, const Args &a, std::uint32_t client_node, double secs, const std::vector<double> &rtts) {
  const LatencyStats st = summarize(rtts, 0.1);
  std::cout << "VR-RESULT backend=" << commpass::net::to_string(protocol) << " requests=" << a.requests << " load=" << a.load
            << " client_node=" << client_node << " clients=" << a.client_nodes << " retransmit_ms=" << a.retransmit_ms
            << " throughput_ops=" << (static_cast<double>(a.requests) / secs) << " p50_us=" << st.p50 << " p99_us=" << st.p99
            << " p999_us=" << st.p999 << " max_us=" << st.max << " mean_us=" << st.mean << '\n';
}

}// namespace vrh
