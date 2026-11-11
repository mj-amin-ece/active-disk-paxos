#include "bench.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <gtest/gtest.h>
#include <stdexcept>
#include <thread>
#include <vector>

// A client that is also a replica must never hold its loop for as long as the engine's liveness bound. A debug build
// takes about a second to sort a million latency samples, long enough for a peer to read it as the node's silence.
// So the samples are sorted off the loop thread while the caller keeps stepping its loop.
TEST(BenchSortServed, SortsTheSamplesWhileTheCallerStepsItsLoop) {
  std::vector<double> samples(400000);
  for (std::size_t index = 0; index < samples.size(); ++index) {
    samples[index] = static_cast<double>(samples.size() - index);
  }

  std::size_t steps = 0;
  bench::sort_served(samples, [&] {
    ++steps;
    std::this_thread::sleep_for(std::chrono::microseconds(200));  // a step of the loop: a poll, a timer
  });

  EXPECT_TRUE(std::ranges::is_sorted(samples));
  EXPECT_EQ(samples.front(), 1.0);
  EXPECT_GE(steps, 1U) << "the loop was stepped while the samples were sorted";
}

// The closed loop returns its samples unsorted. The caller sorts them with `sort_served`, and the percentiles read
// the sorted vector.
TEST(BenchSortServed, ThePercentilesReadTheSortedSamples) {
  std::vector<double> samples{5.0, 1.0, 4.0, 2.0, 3.0};
  bench::sort_served(samples, [] {});
  EXPECT_DOUBLE_EQ(bench::percentile(samples, 0.5), 3.0);
  EXPECT_DOUBLE_EQ(bench::percentile(samples, 1.0), 5.0);
}

// A step that throws while the samples are being sorted propagates its exception after the sorter joined. It does
// not terminate the process on the destructor of a joinable thread.
TEST(BenchSortServed, AThrowingStepPropagatesAfterTheSorterJoined) {
  std::vector<double> samples(200000);
  for (std::size_t index = 0; index < samples.size(); ++index) {
    samples[index] = static_cast<double>(samples.size() - index);
  }
  EXPECT_THROW(bench::sort_served(samples, [] { throw std::runtime_error("the loop failed"); }), std::runtime_error);
  EXPECT_TRUE(std::ranges::is_sorted(samples)) << "the sorter finished before the exception left";
}

// The percentile is by rank: the sample at the floor of the share times the last index, with no interpolation. For
// a share between 0 and 1 that index is never past the last one, so a clamp to the last index changes nothing. The
// test compares the two. `primitives.cpp` takes its percentiles from this function.
TEST(BenchPercentile, TheRankIsTheFloorOfTheShareTimesTheLastIndex) {
  for (std::size_t size = 1; size <= 2000; ++size) {
    std::vector<double> sorted(size);
    for (std::size_t index = 0; index < size; ++index) {
      sorted[index] = static_cast<double>(index);
    }
    for (const double share : {0.0, bench::P50, bench::P99, bench::P999, 1.0}) {
      const auto rank = static_cast<std::size_t>(share * static_cast<double>(size - 1));
      ASSERT_LT(rank, size);
      EXPECT_DOUBLE_EQ(bench::percentile(sorted, share), sorted[std::min(size - 1, rank)]);
    }
  }
  EXPECT_DOUBLE_EQ(bench::percentile({}, bench::P50), 0.0) << "an empty sample has no rank";
}
