#include "backends/rdma/send_fanout.h"

#include <gtest/gtest.h>

using commpass::backends::rdma::SendFanout;

TEST(SendFanoutTest, AnUnarmedSlotOwesOneCompletion) {
  SendFanout fanout(4);
  EXPECT_TRUE(fanout.completed(2));  // a plain send: the first completion releases
  EXPECT_EQ(fanout.pending(2), 0);
}

TEST(SendFanoutTest, ABroadcastReleasesOnTheLastCompletion) {
  SendFanout fanout(4);
  fanout.arm(1, 3);  // three remotes, three work requests on slot 1
  EXPECT_FALSE(fanout.completed(1));
  EXPECT_FALSE(fanout.completed(1));
  EXPECT_TRUE(fanout.completed(1));
  EXPECT_EQ(fanout.pending(1), 0);
  EXPECT_TRUE(fanout.completed(1));  // the slot is plain again afterwards
}

TEST(SendFanoutTest, ZeroRemotesReleasesAtOnce) {
  SendFanout fanout(4);
  fanout.arm(0, 0);  // nothing was posted: the caller releases immediately
  EXPECT_TRUE(fanout.completed(0));
}

TEST(SendFanoutTest, SlotsAreIndependent) {
  SendFanout fanout(4);
  fanout.arm(0, 2);
  EXPECT_TRUE(fanout.completed(3));
  EXPECT_FALSE(fanout.completed(0));
  EXPECT_TRUE(fanout.completed(0));
}
