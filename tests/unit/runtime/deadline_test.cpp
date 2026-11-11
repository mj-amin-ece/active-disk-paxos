// registers::Deadline in isolation: no cluster, no register, no root. The await
// forwarding is checked against a recording fake, which is exactly the
// duck-typing the helper promises: anything with the two await overloads of
// Batch works.
#include "runtime/registers/deadline.h"

#include <chrono>
#include <cstddef>
#include <gtest/gtest.h>
#include <optional>
#include <thread>

using commpass::registers::Deadline;
using namespace std::chrono_literals;

namespace {

/** Records which await overload the deadline picked, and with what. */
struct RecordingBatch {
  std::size_t plain_calls{0};
  std::size_t timed_calls{0};
  std::size_t last_successes{0};
  std::chrono::milliseconds last_timeout{0};
  bool result{true};

  bool await(std::size_t successes) {
    ++plain_calls;
    last_successes = successes;
    return result;
  }

  bool await(std::size_t successes, std::chrono::milliseconds timeout) {
    ++timed_calls;
    last_successes = successes;
    last_timeout = timeout;
    return result;
  }
};

}  // namespace

TEST(DeadlineBudget, DefaultIsUnbounded) {
  const Deadline deadline;
  EXPECT_FALSE(deadline.bounded());
  EXPECT_FALSE(deadline.expired());
}

TEST(DeadlineBudget, NulloptIsUnboundedAndNeverExpires) {
  const Deadline deadline(std::nullopt);
  EXPECT_FALSE(deadline.bounded());
  EXPECT_FALSE(deadline.expired());
  std::this_thread::sleep_for(5ms);
  EXPECT_FALSE(deadline.expired());
}

TEST(DeadlineBudget, UnboundedAwaitUsesTheNoDurationOverload) {
  const Deadline deadline(std::nullopt);
  RecordingBatch batch;
  EXPECT_TRUE(deadline.await(batch, 3));
  EXPECT_EQ(batch.plain_calls, 1U);
  EXPECT_EQ(batch.timed_calls, 0U);
  EXPECT_EQ(batch.last_successes, 3U);
}

TEST(DeadlineBudget, BoundedFutureHasPositiveRemainder) {
  const Deadline deadline(1000ms);
  EXPECT_TRUE(deadline.bounded());
  EXPECT_FALSE(deadline.expired());
  EXPECT_GT(deadline.remaining(), 0ms);
  EXPECT_LE(deadline.remaining(), 1000ms);
}

TEST(DeadlineBudget, BoundedAwaitForwardsThePositiveRemainder) {
  const Deadline deadline(1000ms);
  RecordingBatch batch;
  EXPECT_TRUE(deadline.await(batch, 2));
  EXPECT_EQ(batch.plain_calls, 0U);
  EXPECT_EQ(batch.timed_calls, 1U);
  EXPECT_EQ(batch.last_successes, 2U);
  EXPECT_GT(batch.last_timeout, 0ms);
  EXPECT_LE(batch.last_timeout, 1000ms);
}

TEST(DeadlineBudget, ExpiredBudgetStillReportsAPositiveRemainder) {
  // The clamp: a spent budget must never hand await() a zero or negative
  // duration, which would be a wait that cannot return promptly with false.
  const Deadline deadline(1ms);
  std::this_thread::sleep_for(20ms);
  EXPECT_TRUE(deadline.expired());
  EXPECT_GT(deadline.remaining(), 0ms);
  EXPECT_GE(deadline.remaining(), Deadline::MIN_WAIT);
}

TEST(DeadlineBudget, ExpiredAwaitStillUsesTheDurationOverload) {
  const Deadline deadline(1ms);
  std::this_thread::sleep_for(20ms);
  ASSERT_TRUE(deadline.expired());

  RecordingBatch batch;
  batch.result = false;  // what a real batch reports when the budget ran out
  EXPECT_FALSE(deadline.await(batch, 4));
  EXPECT_EQ(batch.plain_calls, 0U);
  EXPECT_EQ(batch.timed_calls, 1U);
  EXPECT_EQ(batch.last_successes, 4U);
  EXPECT_GE(batch.last_timeout, Deadline::MIN_WAIT);
}
