#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <ostream>
#include <string_view>
#include <thread>
#include <vector>

/*
 * What the register benchmarks share, in the programs' layer:
 * - the quantiles their result lines report and the percentile that computes them;
 * - the settle a client gives its peers;
 * - the closed loop over one register;
 * - the fields every `DSM-RESULT` / `LOAD-RESULT` line ends with, at the precision the result parsers expect.
 *
 * Used by `abd.cpp`, `abd_message.cpp`, `abd_onesided.cpp`, `abd_classic.cpp`, `abd_ycsb.cpp` and `register_load.cpp`.
 * `primitives.cpp` takes the percentile and the two quantiles of its result lines.
 */

/** The register benchmarks' shared measurement and printing helpers. */
namespace bench {

// The quantiles the result lines report.
inline constexpr double P50 = 0.50;    ///< the median
inline constexpr double P99 = 0.99;    ///< the 99th percentile
inline constexpr double P999 = 0.999;  ///< the 99.9th percentile

/** What a measuring node gives its peers to reach their run() loops before its first operation. */
inline constexpr auto PEER_SETTLE = std::chrono::seconds(2);

/** The `share`-quantile of a sorted sample, by rank (no interpolation); 0 for an empty sample. */
[[nodiscard]] inline double percentile(const std::vector<double> &sorted_us, double share) {
  if (sorted_us.empty()) {
    return 0.0;
  }
  const auto rank = static_cast<std::size_t>(share * static_cast<double>(sorted_us.size() - 1));
  return sorted_us[rank];
}

/** A closed loop's outcome: every latency in microseconds, and the seconds the loop took. */
struct Measured {
  /** One sample per operation, in the order they completed: `sort_served` sorts them for the percentiles. */
  std::vector<double> latencies_us;
  double seconds{0.0};
};

/**
 * Sorts a benchmark's samples on a thread of its own while the caller keeps stepping its loop. A client that is also a
 * replica must never hold its loop for as long as the register engine's liveness bound, one second by default. A sort
 * of a million samples can take that long in a debug build, and a writer that needs the node would take the silence
 * for a failure. `step` is called until the sort is done. The callers pass the instance's `step(1ms)`, which serves
 * what arrived meanwhile.
 */
template<typename Step>
void sort_served(std::vector<double> &samples, Step &&step) {
  std::atomic<bool> done{false};
  // The sorter is joined at scope exit, a throwing step included: the exception leaves after the sort.
  const std::jthread sorter([&] {
    std::ranges::sort(samples);
    done.store(true, std::memory_order_release);
  });

  while (!done.load(std::memory_order_acquire)) {
    step();
  }
}

/**
 * Runs the closed loop of the single-register benchmarks: `ops` operations one after the other on `reg`, a writer
 * writing its operation index, a reader reading. Each latency is sampled around the operation alone. The samples
 * come back unsorted: the caller sorts them with `sort_served`, stepping its loop meanwhile.
 */
template<typename Register>
Measured single_register_loop(Register &reg, bool is_writer, std::uint64_t ops) {
  Measured measured;
  measured.latencies_us.reserve(ops);

  const auto start = std::chrono::steady_clock::now();
  for (std::uint64_t index = 0; index < ops; ++index) {
    const auto before = std::chrono::steady_clock::now();
    if (is_writer) {
      reg.write(static_cast<std::uint16_t>(index));
    } else {
      (void) reg.read();
    }
    const auto after = std::chrono::steady_clock::now();
    measured.latencies_us.push_back(std::chrono::duration<double, std::micro>(after - before).count());
  }
  measured.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  return measured;
}

/**
 * Prints the throughput field as every result line has it: ` thr_ops_s=` with no decimals. It leaves the stream in
 * fixed notation with two decimals, for the percentile fields that follow.
 */
inline void print_rate(std::ostream &out, std::uint64_t ops, double seconds) {
  out << std::fixed << std::setprecision(0) << " thr_ops_s=" << (static_cast<double>(ops) / seconds)
      << std::setprecision(2);
}

/**
 * Prints the three percentile fields of a sorted sample: ` <prefix>p50_us=... <prefix>p99_us=... <prefix>p999_us=...`.
 */
inline void print_percentiles(std::ostream &out, std::string_view prefix, const std::vector<double> &sorted_us) {
  out << ' ' << prefix << "p50_us=" << percentile(sorted_us, P50) << ' ' << prefix
      << "p99_us=" << percentile(sorted_us, P99) << ' ' << prefix << "p999_us=" << percentile(sorted_us, P999);
}

}  // namespace bench
