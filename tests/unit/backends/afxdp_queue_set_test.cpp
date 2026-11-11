// AF_XDP's queue set: the request (`SystemConfiguration::queues`) resolved
// against what the NIC does, into the set of queues the backend binds one
// socket each to. The NIC either steers a flow with an ntuple rule or spreads
// flows by RSS over its RX queues.
// - Empty: one steered queue, or every queue without steering.
// - One queue with steering: that queue.
// - Several with steering: refused (one flow goes to one queue).
// - A proper subset without steering: refused (a subset misses flows).
// - A queue the NIC lacks: refused.
#include "backends/afxdp/queue_set.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

using commpass::ConfigError;
using commpass::ErrorCode;
using commpass::backends::afxdp::QueueSet;
using commpass::backends::afxdp::resolve_queue_set;

namespace {
std::string refusal(const std::vector<unsigned> &request, bool steerable, unsigned rx_queues) {
  try {
    (void) resolve_queue_set(request, steerable, rx_queues);
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::QUEUES);
    return error.what();
  }
  return "";
}
}  // namespace

TEST(QueueSet, AnEmptyRequestOnASteeringNicIsQueueZeroSteered) {
  const QueueSet set = resolve_queue_set({}, true, 16);
  EXPECT_EQ(set.mask, 1U);
  EXPECT_TRUE(set.steered);
  EXPECT_EQ(set.queues(), std::vector<unsigned>{0});
  EXPECT_EQ(set.size(), 1U);
}

TEST(QueueSet, AnEmptyRequestWithoutSteeringIsEveryQueue) {
  const QueueSet set = resolve_queue_set({}, false, 8);
  EXPECT_EQ(set.mask, 0xFFU);
  EXPECT_FALSE(set.steered);
  EXPECT_EQ(set.queues(), (std::vector<unsigned>{0, 1, 2, 3, 4, 5, 6, 7}));

  const QueueSet one = resolve_queue_set({}, false, 1);
  EXPECT_EQ(one.mask, 1U) << "one queue: the set is {0}, as a veth's";
  EXPECT_FALSE(one.steered);
}

TEST(QueueSet, OneQueueWithSteeringIsThatQueue) {
  const QueueSet set = resolve_queue_set(std::vector<unsigned>{3}, true, 16);
  EXPECT_EQ(set.mask, 0b1000U);
  EXPECT_TRUE(set.steered);
  EXPECT_EQ(set.queues(), std::vector<unsigned>{3});
}

// Two queues with steering throw `ConfigError` (`queues`) with the reason.
TEST(QueueSet, TwoQueuesWithSteeringAreRefused) {
  const std::string what = refusal({0, 1}, true, 16);
  ASSERT_FALSE(what.empty()) << "accepted";
  EXPECT_NE(what.find("one flow goes to one queue"), std::string::npos) << what;
  EXPECT_NE(what.find("{0,1}"), std::string::npos) << what;
}

// A proper subset without steering misses flows, so it throws `ConfigError` (`queues`).
TEST(QueueSet, ASubsetWithoutSteeringIsRefused) {
  const std::string what = refusal({0, 1}, false, 8);
  ASSERT_FALSE(what.empty()) << "accepted";
  EXPECT_NE(what.find("a subset misses flows"), std::string::npos) << what;
  EXPECT_NE(what.find("8 RX queues"), std::string::npos) << what;
}

TEST(QueueSet, EveryQueueWithoutSteeringIsAccepted) {
  const QueueSet set = resolve_queue_set(std::vector<unsigned>{3, 1, 0, 2}, false, 4);
  EXPECT_EQ(set.mask, 0xFU);
  EXPECT_FALSE(set.steered);
  EXPECT_EQ(set.queues(), (std::vector<unsigned>{0, 1, 2, 3})) << "in order, whatever the request's";

  const QueueSet one = resolve_queue_set(std::vector<unsigned>{0}, false, 1);
  EXPECT_EQ(one.mask, 1U) << "{0} of one queue is every queue";
}

TEST(QueueSet, AQueueTheNicLacksIsRefused) {
  const std::string what = refusal({9}, true, 8);
  ASSERT_FALSE(what.empty()) << "accepted";
  EXPECT_NE(what.find("queue 9"), std::string::npos) << what;
  EXPECT_NE(what.find("8 RX queue"), std::string::npos) << what;
  EXPECT_FALSE(refusal({64}, false, 100).empty()) << "a queue past the mask's 64 bits";
}

TEST(QueueSet, DisjointAndToString) {
  const QueueSet first = resolve_queue_set(std::vector<unsigned>{0}, true, 4);
  const QueueSet second = resolve_queue_set(std::vector<unsigned>{1}, true, 4);
  const QueueSet all = resolve_queue_set({}, false, 4);

  EXPECT_TRUE(first.disjoint(second));
  EXPECT_FALSE(first.disjoint(all));
  EXPECT_FALSE(first.disjoint(first));
  EXPECT_EQ(first.to_string(), "{0}");
  EXPECT_EQ(all.to_string(), "{0,1,2,3}");
}

// An unsteerable NIC with more RX queues than the mask names (64) must not bind a silent subset, which would miss
// the flows RSS places on the rest. It throws `ConfigError` (`queues`). With steering one queue serves, whatever the
// count.
TEST(QueueSet, MoreQueuesThanTheMaskHoldsAreRefusedWithoutSteering) {
  const std::string what = refusal({}, false, 96);
  ASSERT_FALSE(what.empty()) << "accepted: 64 sockets of 96 queues miss the flows RSS places on the rest";
  EXPECT_NE(what.find("96 RX queues"), std::string::npos) << what;
  EXPECT_NE(what.find("64"), std::string::npos) << what;

  const QueueSet steered = resolve_queue_set({}, true, 96);
  EXPECT_EQ(steered.mask, 1U) << "steering sends every flow to queue 0: the count does not matter";
  EXPECT_EQ(resolve_queue_set({}, false, 64).size(), 64U) << "exactly the mask's width is every queue";
}
