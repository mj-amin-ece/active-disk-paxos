#pragma once

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <span>
#include <string>
#include <string_view>

/*
 * The per-operation latency dump the YCSB-style runners write (the programs' layer): one row per operation, in
 * operation order, next to the summary line they print. Percentile summaries cannot reconstruct a distribution, so the
 * raw samples are what a latency-CDF figure needs. The `DSM-RESULT` line only summarizes. Two benchmarks write the
 * dump: the CAS-ABD mix (`examples/abd_ycsb.cpp`) and the classic-ABD one (`examples/abd_classic.cpp`). One script
 * parses both dumps to compare them. A copied writer is how the two would drift (a renamed column, three decimals
 * instead of two), and the drift would only show in the plots. The format is pinned by
 * `examples/protocols/tests/abd_classic_test.cpp`.
 */

namespace bench {

/** One measured operation: its kind ('g' = get / read, 'u' = update / write) and its latency. */
struct Sample {
  char kind;
  double us;  ///< the latency, in microseconds
};

/** The CSV header, byte for byte. */
inline constexpr std::string_view DUMP_HEADER = "kind,us";

/**
 * Write `samples` to `<dir>/<node>.csv`, creating `dir` if it does not exist.
 *
 * Latencies are written with two decimals (fixed), which is finer than any of these paths resolves and keeps the
 * file small. Throws `std::filesystem::filesystem_error` when the directory cannot be created.
 *
 * \param dir the dump directory (created if missing)
 * \param node this process's node name: the file stem. Co-hosted processes must carry distinct names or they would
 *        overwrite one another's dump.
 * \param samples the operations, in operation order
 * \return true if every byte reached the file
 */
[[nodiscard]] inline bool write_latency_dump(const std::string &dir, const std::string &node,
                                             std::span<const Sample> samples) {
  std::filesystem::create_directories(dir);
  std::ofstream dump(dir + "/" + node + ".csv");
  dump << DUMP_HEADER << '\n' << std::fixed << std::setprecision(2);
  for (const auto &sample : samples) {
    dump << sample.kind << ',' << sample.us << '\n';
  }

  // Flush before the check: the destructor's own flush runs after it, so a tail write error would otherwise escape
  // unreported.
  dump.flush();
  return dump.good();
}

}  // namespace bench
