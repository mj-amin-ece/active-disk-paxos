#include "runtime/registers/core.h"

#include <gtest/gtest.h>
#include <vector>

using namespace commpass::registers;

TEST(ReplyCache, FreshCacheExecutesFirstOpAndDropsZero) {
  const ReplyCache cache;
  EXPECT_EQ(cache.check(0, 0), ReplayVerdict::DROP);  // op_id 0 is never issued
  EXPECT_EQ(cache.check(1, 0), ReplayVerdict::EXECUTE);
  EXPECT_EQ(cache.op_id(), 0U);
}

TEST(ReplyCache, SameOpIdReplaysNewerExecutesOlderDrops) {
  ReplyCache cache;
  const std::vector<std::uint8_t> prior{0x5a, 0x5b};
  cache.store(7, 0, MsgType::CAS_REPLY, 1, prior);

  EXPECT_EQ(cache.check(7, 0), ReplayVerdict::REPLAY);
  EXPECT_EQ(cache.op_id(), 7U);
  EXPECT_EQ(cache.type(), MsgType::CAS_REPLY);
  EXPECT_EQ(cache.detail(), 1U);
  ASSERT_EQ(cache.value().size(), 2U);
  EXPECT_EQ(cache.value()[0], 0x5a);
  EXPECT_EQ(cache.check(8, 0), ReplayVerdict::EXECUTE);
  EXPECT_EQ(cache.check(6, 0), ReplayVerdict::DROP);

  // A newer store overwrites the single entry. One op in flight per client and register is the engine's rule: a
  // second batch on a register throws `LogicError` (`register-use`).
  cache.store(8, 0, MsgType::WRITE_ACK, 0, {});
  EXPECT_EQ(cache.check(7, 0), ReplayVerdict::DROP);
  EXPECT_EQ(cache.check(8, 0), ReplayVerdict::REPLAY);
  EXPECT_TRUE(cache.value().empty());
}

// The entry is per (client, register) and remembers which register the cached reply answers: a replay is a
// retransmission of the same op on the same register, nothing else. The DROP rule stays op-id based, since an older op
// id is stale whatever register it names.
TEST(ReplyCache, ReplayRequiresTheCachedRegisterToo) {
  ReplyCache cache;
  const std::vector<std::uint8_t> prior{0x5a, 0x5b};
  cache.store(7, 2, MsgType::CAS_REPLY, 1, prior);

  EXPECT_EQ(cache.reg_id(), 2U);
  EXPECT_EQ(cache.check(7, 2), ReplayVerdict::REPLAY);

  // Same op id on another register cannot happen under the one-op-in-flight
  // discipline; the cache treats it as a fresh op rather than replaying a
  // reply about a different register.
  EXPECT_EQ(cache.check(7, 3), ReplayVerdict::EXECUTE);
  EXPECT_EQ(cache.check(6, 2), ReplayVerdict::DROP);
  EXPECT_EQ(cache.check(6, 3), ReplayVerdict::DROP);
  EXPECT_EQ(cache.check(8, 3), ReplayVerdict::EXECUTE);

  // Overwriting with the other register retires the old pair entirely.
  cache.store(8, 3, MsgType::WRITE_ACK, 0, {});
  EXPECT_EQ(cache.reg_id(), 3U);
  EXPECT_EQ(cache.check(7, 2), ReplayVerdict::DROP);
  EXPECT_EQ(cache.check(8, 2), ReplayVerdict::EXECUTE);
  EXPECT_EQ(cache.check(8, 3), ReplayVerdict::REPLAY);
}
