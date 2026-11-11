#include "fd_core.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>

// The rules of the register plane, as pure functions. The plane's crons apply them to what a one-op batch returned.

// The pull rule over a register read. A failed read is a suspicion. So is the same value twice, which covers the
// zero a register holds before its first heartbeat. A new value is life.
TEST(FdRegisterPull, TheSameValueTwiceIsASuspicionAndAFailedReadToo) {
  fd::RegisterPull pull;
  EXPECT_TRUE(pull.suspect(std::nullopt)) << "a failed read";
  EXPECT_FALSE(pull.suspect(3));
  EXPECT_TRUE(pull.suspect(3)) << "the same value twice";
  EXPECT_FALSE(pull.suspect(4));
  EXPECT_FALSE(pull.suspect(5));
  EXPECT_TRUE(pull.suspect(5));
}

// A tick that finds its batch still open skips and counts. A second batch on the register would make the engine
// throw `LogicError` (`register-use`), and the throw would end the detector from inside its cron.
TEST(FdRegisterPlane, ATickWithTheBatchOpenIsSkippedAndCounted) {
  std::size_t skipped = 0;
  EXPECT_TRUE(fd::tick_or_skip(/*batch_open*/ false, skipped));
  EXPECT_EQ(skipped, 0U);
  EXPECT_FALSE(fd::tick_or_skip(/*batch_open*/ true, skipped));
  EXPECT_EQ(skipped, 1U);
  EXPECT_FALSE(fd::tick_or_skip(true, skipped));
  EXPECT_EQ(skipped, 2U);
  EXPECT_TRUE(fd::tick_or_skip(false, skipped));
  EXPECT_EQ(skipped, 2U);
}
