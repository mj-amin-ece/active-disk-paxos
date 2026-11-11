#pragma once
// Benchmark scaffolding shared by the clean failure-detector programs under examples/clean/:
// - the command line, through the examples' shared parser;
// - the isolation knobs, read from the environment;
// - the gap histogram from which the paper's FP(T) curves are derived;
// - the run timer that prints the summary and exits.
// None of it is detector logic. The paper's lines-of-code table counted this header apart from the protocol files,
// the way it counted the args/persistence modules of the FiDe repository. This is the paper's header
// (analysis/loc/programs/fd_harness.h) on the current API.

#include "args.h"
#include "commpass.h"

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
#include <string>
#include <string_view>
#include <thread>

namespace cfd {

/** The steady clock in nanoseconds. */
inline std::uint64_t steady_ns() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

/** The command line, parsed: `<iface> <backend> <hb_us> <check_us|timeout_us> <run_s> name=ip name=ip ...` */
struct Args {
  std::string iface;
  std::optional<commpass::backends::Kind> backend;
  std::chrono::microseconds heartbeat{};
  std::chrono::microseconds window{};  // the interval the experiments sweep: a check period or a timeout
  unsigned long run_s{};
  commpass::Commpass::RemoteNodesList peers;
  std::uint32_t n{};                                // how many peers the command line names, this node among them
  std::string heartbeat_argument, window_argument;  // the two intervals as typed, for the record lines
};

/** The positions of the arguments on the command line. */
inline constexpr int IFACE_ARGUMENT = 1;
inline constexpr int BACKEND_ARGUMENT = 2;
inline constexpr int HEARTBEAT_ARGUMENT = 3;
inline constexpr int WINDOW_ARGUMENT = 4;
inline constexpr int RUN_ARGUMENT = 5;
inline constexpr int FIRST_PEER_ARGUMENT = 6;

/** The fewest peers on the command line: a detector monitors another node. */
inline constexpr int MIN_PEERS = 2;

/** The seconds between two `FD-FP-COUNT` lines of the run timer. */
inline constexpr unsigned long COUNT_PERIOD_S = 5;

/** Turns the false positives per second into the summary line's `fp_per_min`. */
inline constexpr double SECONDS_PER_MINUTE = 60.0;

/**
 * Parses the command line. Too few words print the usage line, a bad word prints the parser's message, and both exit
 * with status 1. `window_name` is the window's word in those texts: `check_us` or `timeout_us`. With `rdma_only`, a
 * backend word other than `rdma` and `auto` is a bad word.
 */
inline Args parse_args(int argc, char **argv, const char *window_name, bool rdma_only) {
  if (argc < FIRST_PEER_ARGUMENT + MIN_PEERS) {
    std::cerr << "usage: " << argv[0] << " <iface> <backend> <hb_us> <" << window_name
              << "> <run_s> name=ip name=ip ... (>=2 peers)\n";
    std::exit(1);
  }

  Args args;
  try {
    args.iface = argv[IFACE_ARGUMENT];
    args.backend = examples::args::parse_backend(argv[BACKEND_ARGUMENT]);
    if (rdma_only && args.backend != commpass::backends::Kind::RDMA && args.backend.has_value()) {
      throw examples::args::Usage("backend must be rdma|auto (one-sided heartbeats are RDMA-only)");
    }
    args.heartbeat = std::chrono::microseconds(examples::args::parse_count(argv[HEARTBEAT_ARGUMENT], "hb_us", 1));
    args.window = std::chrono::microseconds(examples::args::parse_count(argv[WINDOW_ARGUMENT], window_name, 1));
    args.run_s = examples::args::parse_count(argv[RUN_ARGUMENT], "run_s", 1);
    args.heartbeat_argument = argv[HEARTBEAT_ARGUMENT];
    args.window_argument = argv[WINDOW_ARGUMENT];
    args.peers = examples::args::parse_peers(examples::args::words_from(argc, argv, FIRST_PEER_ARGUMENT), MIN_PEERS);
  } catch (const examples::args::Usage &error) {
    std::cerr << error.what() << '\n';
    std::exit(1);
  }

  args.n = static_cast<std::uint32_t>(args.peers.size());
  return args;
}

/** Returns this node's position in the peer list, or exits when the node is not in it. */
inline std::uint32_t my_index(commpass::Commpass &instance, const commpass::Commpass::RemoteNodesList &peers) {
  try {
    return static_cast<std::uint32_t>(examples::args::index_of(peers, instance.local_system().name()));
  } catch (const examples::args::Usage &) {
    std::cerr << "local node " << instance.local_system().name() << " not in peer list\n";
    std::exit(1);
  }
}

/** Reads FD_ISOLATION=none|balanced|high as the instance's isolation level. Unset or empty is none. Another word
 * throws `examples::args::Usage`. */
inline commpass::system::IsolationLevel isolation_from_env() {
  const char *env = std::getenv("FD_ISOLATION");
  return examples::args::parse_isolation((env != nullptr && *env != '\0') ? env : "none");
}

/** The level's word for the config line. */
inline const char *isolation_name(commpass::system::IsolationLevel level) {
  using commpass::system::IsolationLevel;
  switch (level) {
    case IsolationLevel::NONE: return "none";
    case IsolationLevel::BALANCED: return "balanced";
    case IsolationLevel::HIGH_PERFORMANCE: return "high";
  }
  return "none";
}

/** Reads FD_KERNEL_CORES=ignore|prefer|require as the instance's rule for the kernel-isolated cores. Unset or empty is
 * ignore; another word exits. */
inline commpass::system::KernelIsolatedCores kernel_cores_from_env() {
  using commpass::system::KernelIsolatedCores;
  const char *env = std::getenv("FD_KERNEL_CORES");
  const std::string_view word = (env != nullptr) ? env : "";
  if (word.empty() || word == "ignore") {
    return KernelIsolatedCores::IGNORE;
  }
  if (word == "prefer") {
    return KernelIsolatedCores::PREFER;
  }
  if (word == "require") {
    return KernelIsolatedCores::REQUIRE;
  }
  std::cerr << "FD_KERNEL_CORES must be ignore|prefer|require\n";
  std::exit(1);
}

/** Builds the instance's options from the backend word, the isolation level and the kernel-cores rule. */
inline commpass::Commpass::Options options(const Args &args, commpass::system::IsolationLevel isolation) {
  return commpass::Commpass::Options{
      .backend = args.backend,
      .system = {.isolation_level = isolation, .kernel_isolated_cores = kernel_cores_from_env()}};
}

/** Raises the calling thread one level above its inherited real-time priority. Under SCHED_FIFO the loop spins for the
 * busy-wait crons and never yields, so the run timer calls this first. It does nothing under a policy that is neither
 * SCHED_FIFO nor SCHED_RR. */
inline void boost_service_thread_priority() noexcept {
  const int policy = sched_getscheduler(0);
  if (policy != SCHED_FIFO && policy != SCHED_RR) {
    return;
  }

  sched_param parameters{};
  if (sched_getparam(0, &parameters) != 0) {
    return;
  }

  parameters.sched_priority = std::min(sched_get_priority_max(policy), parameters.sched_priority + 1);
  (void) sched_setscheduler(0, policy, &parameters);
}

/** Log-spaced histogram of the gaps between consecutive observed heartbeats. A gap G contributes floor(G/T) false
 * positives at timeout T, so one run yields the whole FP(T) curve (20 buckets per decade, from 10 us to 10 s). */
struct GapHistogram {
  static constexpr int BUCKETS_PER_DECADE = 20;
  static constexpr double MIN_US = 10.0;
  static constexpr int DECADES = 6;
  static constexpr int BUCKET_COUNT = BUCKETS_PER_DECADE * DECADES;

  std::array<std::atomic<std::uint64_t>, BUCKET_COUNT> buckets{};
  std::atomic<std::uint64_t> under{0};  // how many gaps were shorter than `MIN_US`
  std::atomic<std::uint64_t> over{0};   // how many were past the last bucket

  /** Adds one gap to its bucket (or to `under` / `over`). */
  void add(std::uint64_t gap_ns) noexcept {
    const double gap_us = static_cast<double>(gap_ns) / 1e3;
    if (gap_us < MIN_US) {
      under.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    const int bucket = static_cast<int>(static_cast<double>(BUCKETS_PER_DECADE) * std::log10(gap_us / MIN_US));
    if (bucket >= BUCKET_COUNT) {
      over.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    buckets[static_cast<std::size_t>(bucket)].fetch_add(1, std::memory_order_relaxed);
  }

  /** The `FD-GAP-HIST` record line. */
  [[nodiscard]] std::string dump_line(const char *variant, std::uint32_t links, unsigned long observed_s) const {
    std::ostringstream line;
    line << "FD-GAP-HIST variant=" << variant << " links=" << links << " obs_s=" << observed_s << " min_us=" << MIN_US
         << " bpd=" << BUCKETS_PER_DECADE << " under=" << under.load() << " over=" << over.load() << " data=";

    // The data field: the buckets that are not empty, as `index:count` pairs.
    bool first = true;
    for (int bucket = 0; bucket < BUCKET_COUNT; ++bucket) {
      const auto count = buckets[static_cast<std::size_t>(bucket)].load();
      if (count == 0) {
        continue;
      }
      if (!first) {
        line << ',';
      }
      line << bucket << ':' << count;
      first = false;
    }
    return line.str();
  }
};

/** Prints the `FD-CONFIG` record line. */
inline void log_config(commpass::Commpass &instance, std::uint32_t index, const char *variant, const Args &args,
                       const char *window_name, std::uint32_t links, commpass::system::IsolationLevel isolation) {
  std::cout << "FD-CONFIG node=" << instance.local_system().name() << " index=" << index << " n=" << args.n
            << " variant=" << variant << " hb_us=" << args.heartbeat_argument << ' ' << window_name << '='
            << args.window_argument << " links=" << links << " isolation=" << isolation_name(isolation)
            << " backend=" << commpass::backends::to_string(instance.backend_kind()) << " t_steady_ns=" << steady_ns()
            << '\n';
}

/** Starts the run timer, a detached thread. It prints a count every `COUNT_PERIOD_S` seconds, then the histogram and
 * the summary after `run_s` seconds, and exits the process. */
inline void run_timer_and_exit(const std::shared_ptr<std::atomic<std::uint64_t>> &false_positives,
                               const std::shared_ptr<GapHistogram> &histogram, const Args &args, std::uint32_t links,
                               const char *variant, const char *window_name) {
  std::thread([false_positives, histogram, run_s = args.run_s, links, variant, window_name,
               heartbeat_argument = args.heartbeat_argument, window_argument = args.window_argument] {
    boost_service_thread_priority();
    for (unsigned long second = 0; second < run_s; ++second) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
      if ((second + 1) % COUNT_PERIOD_S == 0) {
        std::cout << "FD-FP-COUNT fp=" << false_positives->load() << " elapsed_s=" << (second + 1) << '\n'
                  << std::flush;
      }
    }

    std::cout << histogram->dump_line(variant, links, run_s) << '\n' << std::flush;
    const std::uint64_t total = false_positives->load();
    std::cout << "FD-FP-SUMMARY variant=" << variant << " hb_us=" << heartbeat_argument << ' ' << window_name << '='
              << window_argument << " links=" << links << " fp=" << total << " elapsed_s=" << run_s
              << " fp_per_min=" << (static_cast<double>(total) / static_cast<double>(run_s) * SECONDS_PER_MINUTE)
              << '\n'
              << std::flush;

    // The process ends here without running a destructor, as the paper's header ends it. So the instance does not
    // restore what FD_ISOLATION changed on the host. `fd.cpp` stops its loop and returns from `main` instead.
    std::_Exit(0);
  }).detach();
}

}  // namespace cfd
