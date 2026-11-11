#pragma once
// Benchmark scaffolding shared by the clean failure-detector examples under
// examples/clean/: argument parsing, the harness's isolation knobs, the gap
// histogram from which the paper's FP(T) curves are derived, and the run
// timer that prints the summary and exits. None of it is detector logic. The
// paper's lines-of-code table counts this header apart from the protocol
// files, the way it counts the FiDe repository's args/persistence modules.
#include "commpass.h"
#include "net/backends/method.h"
#include "system/cpu/isolation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <sched.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace fd {

inline std::uint64_t steady_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/** `<iface> <backend> <hb_us> <x_us> <run_s> name=ip name=ip ...` */
struct Args {
  std::string iface;
  std::optional<commpass::net::CommunicationMethod> method;
  std::chrono::microseconds hb{};
  std::chrono::microseconds x{};// the swept interval: a check period or a timeout
  unsigned long run_s{};
  commpass::Commpass::RemoteNodesList peers;
  std::uint32_t n{};
  std::string hb_arg, x_arg;
};

inline std::optional<commpass::net::CommunicationMethod> parse_backend(const std::string &s, bool rdma_only) {
  using commpass::net::CommunicationMethod;
  if (s == "rdma") return CommunicationMethod::RDMA;
  if (s == "auto") return std::nullopt;
  if (!rdma_only && s == "udp") return CommunicationMethod::UDP;
  if (!rdma_only && s == "afxdp") return CommunicationMethod::AFXDP;
  throw std::runtime_error(rdma_only ? "backend must be rdma|auto (one-sided heartbeats are RDMA-only)" : "backend must be udp|afxdp|rdma|auto");
}

inline std::chrono::microseconds parse_us_arg(const char *arg) {
  const long long us = std::stoll(arg);
  if (us <= 0) throw std::runtime_error("intervals must be > 0 us");
  return std::chrono::microseconds(us);
}

/** Parses the command line, or prints the usage line and exits. */
inline Args parse_args(int argc, char **argv, const char *x_name, bool rdma_only) {
  if (argc < 8) {
    std::cerr << "usage: " << argv[0] << " <iface> <backend> <hb_us> <" << x_name << "> <run_s> name=ip name=ip ... (>=2 peers)\n";
    std::exit(1);
  }
  Args a;
  a.iface = argv[1];
  a.method = parse_backend(argv[2], rdma_only);
  a.hb = parse_us_arg(argv[3]);
  a.x = parse_us_arg(argv[4]);
  a.run_s = std::stoul(argv[5]);
  a.hb_arg = argv[3];
  a.x_arg = argv[4];
  for (int i = 6; i < argc; ++i) {
    const std::string p = argv[i];
    const auto eq = p.find('=');
    if (eq == std::string::npos) {
      std::cerr << "peer must be name=ip: " << p << '\n';
      std::exit(1);
    }
    a.peers.emplace_back(p.substr(0, eq), p.substr(eq + 1));
  }
  a.n = static_cast<std::uint32_t>(a.peers.size());
  if (a.n < 2) {
    std::cerr << "need >= 2 nodes\n";
    std::exit(1);
  }
  return a;
}

/** This node's position in the peer list, or exit. */
inline std::uint32_t my_index(commpass::Commpass &instance, const commpass::Commpass::RemoteNodesList &peers) {
  const std::string me = instance.local_system().name();
  for (std::size_t i = 0; i < peers.size(); ++i) {
    if (peers[i].first == me) return static_cast<std::uint32_t>(i);
  }
  std::cerr << "local node " << me << " not in peer list\n";
  std::exit(1);
}

// FD_ISOLATION=none|balanced|high -> Options::isolation_level
inline commpass::system::IsolationLevel parse_isolation_env() {
  using commpass::system::IsolationLevel;
  const char *env = std::getenv("FD_ISOLATION");
  const std::string_view v = (env != nullptr) ? env : "";
  if (v.empty() || v == "none") return IsolationLevel::NONE;
  if (v == "balanced") return IsolationLevel::BALANCED;
  if (v == "high") return IsolationLevel::HIGH_PERFORMANCE;
  throw std::runtime_error("FD_ISOLATION must be none|balanced|high");
}

inline const char *isolation_name(commpass::system::IsolationLevel lvl) {
  using commpass::system::IsolationLevel;
  switch (lvl) {
    case IsolationLevel::NONE: return "none";
    case IsolationLevel::BALANCED: return "balanced";
    case IsolationLevel::HIGH_PERFORMANCE: return "high";
  }
  return "none";
}

// FD_KERNEL_CORES=ignore|prefer|require -> Options::kernel_isolated_cores
inline commpass::system::KernelIsolatedCores parse_kernel_cores_env() {
  using commpass::system::KernelIsolatedCores;
  const char *env = std::getenv("FD_KERNEL_CORES");
  const std::string_view v = (env != nullptr) ? env : "";
  if (v.empty() || v == "ignore") return KernelIsolatedCores::IGNORE;
  if (v == "prefer") return KernelIsolatedCores::PREFER;
  if (v == "require") return KernelIsolatedCores::REQUIRE;
  throw std::runtime_error("FD_KERNEL_CORES must be ignore|prefer|require");
}

inline commpass::Commpass::Options options(const Args &a, commpass::system::IsolationLevel isolation) {
  return commpass::Commpass::Options{.communication_method = a.method, .isolation_level = isolation, .kernel_isolated_cores = parse_kernel_cores_env()};
}

// Under a SCHED_FIFO harness the busy-wait crons never yield and FIFO does not
// preempt equal priority: a service thread sharing their cores would starve.
// The run timer bumps itself one level above the inherited priority. No-op
// under normal CFS scheduling.
inline void boost_service_thread_priority() noexcept {
  const int policy = sched_getscheduler(0);
  if (policy != SCHED_FIFO && policy != SCHED_RR) return;
  sched_param p{};
  if (sched_getparam(0, &p) != 0) return;
  p.sched_priority = std::min(sched_get_priority_max(policy), p.sched_priority + 1);
  (void) sched_setscheduler(0, policy, &p);
}

// Log-spaced histogram of the gaps between consecutive observed heartbeats:
// a gap G contributes floor(G/T) false positives at timeout T, so one run
// yields the whole FP(T) curve. 20 buckets per decade over 10 us .. 10 s.
struct GapHistogram {
  static constexpr int BUCKETS_PER_DECADE = 20;
  static constexpr double MIN_US = 10.0;
  static constexpr int DECADES = 6;
  static constexpr int NB = BUCKETS_PER_DECADE * DECADES;

  std::array<std::atomic<std::uint64_t>, NB> buckets{};
  std::atomic<std::uint64_t> under{0};
  std::atomic<std::uint64_t> over{0};

  void add(std::uint64_t gap_ns) noexcept {
    const double us = static_cast<double>(gap_ns) / 1e3;
    if (us < MIN_US) {
      under.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    const int i = static_cast<int>(static_cast<double>(BUCKETS_PER_DECADE) * std::log10(us / MIN_US));
    if (i >= NB) {
      over.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    buckets[static_cast<std::size_t>(i)].fetch_add(1, std::memory_order_relaxed);
  }

  [[nodiscard]] std::string dump_line(const char *variant, std::uint32_t links, unsigned long obs_s) const {
    std::ostringstream o;
    o << "FD-GAP-HIST variant=" << variant << " links=" << links << " obs_s=" << obs_s
      << " min_us=" << MIN_US << " bpd=" << BUCKETS_PER_DECADE
      << " under=" << under.load() << " over=" << over.load() << " data=";
    bool first = true;
    for (int i = 0; i < NB; ++i) {
      const auto c = buckets[static_cast<std::size_t>(i)].load();
      if (c == 0) continue;
      if (!first) o << ',';
      o << i << ':' << c;
      first = false;
    }
    return o.str();
  }
};

inline void log_config(const std::string &me, std::uint32_t index, std::uint32_t n, const char *variant, const Args &a, const char *x_name,
                       std::uint32_t links, commpass::system::IsolationLevel isolation, commpass::net::CommunicationMethod protocol) {
  std::cout << "FD-CONFIG node=" << me << " index=" << index << " n=" << n << " variant=" << variant
            << " hb_us=" << a.hb_arg << ' ' << x_name << '=' << a.x_arg << " links=" << links
            << " isolation=" << isolation_name(isolation) << " backend=" << commpass::net::to_string(protocol)
            << " t_steady_ns=" << steady_ns() << '\n';
}

/** Periodic count, then the histogram and the summary; then exit. Detached. */
inline void run_timer_and_exit(const std::shared_ptr<std::atomic<std::uint64_t>> &fp, const std::shared_ptr<GapHistogram> &hist, const Args &a,
                               std::uint32_t links, const char *variant, const char *x_name) {
  std::thread([fp, hist, run_s = a.run_s, links, variant, x_name, hb_arg = a.hb_arg, x_arg = a.x_arg] {
    boost_service_thread_priority();
    for (unsigned long t = 0; t < run_s; ++t) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if ((t + 1) % 5 == 0) std::cout << "FD-FP-COUNT fp=" << fp->load() << " elapsed_s=" << (t + 1) << '\n'
                                      << std::flush;
    }
    std::cout << hist->dump_line(variant, links, run_s) << '\n'
              << std::flush;
    const std::uint64_t total = fp->load();
    const double per_min = static_cast<double>(total) / static_cast<double>(run_s) * 60.0;
    std::cout << "FD-FP-SUMMARY variant=" << variant << " hb_us=" << hb_arg << ' ' << x_name << '=' << x_arg
              << " links=" << links << " fp=" << total << " elapsed_s=" << run_s << " fp_per_min=" << per_min << '\n'
              << std::flush;
    std::_Exit(0);
  }).detach();
}

}// namespace fd
