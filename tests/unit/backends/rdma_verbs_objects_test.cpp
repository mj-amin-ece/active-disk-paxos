// The verbs objects are ordinary classes. A completion queue and a queue pair
// own their driver handle through a unique_ptr with a logging deleter. They
// move like any value, never copy, and carry nothing of the driver's struct in
// their own layout. A driver-allocated ibv_cq or ibv_qp is never reinterpreted
// as a C++ object.
#include "backends/rdma/completion_queue.h"
#include "backends/rdma/queue_pair/rc_queue_pair.h"
#include "backends/rdma/queue_pair/uc_queue_pair.h"
#include "backends/rdma/queue_pair/ud_queue_pair.h"

#include <gtest/gtest.h>
#include <type_traits>

using commpass::backends::rdma::CompletionQueue;
using commpass::backends::rdma::RCQueuePair;
using commpass::backends::rdma::UCQueuePair;
using commpass::backends::rdma::UDQueuePair;

template<typename Verbs>
constexpr bool OWNS_ITS_HANDLE_LIKE_A_VALUE = std::is_nothrow_move_constructible_v<Verbs>
    && std::is_nothrow_move_assignable_v<Verbs> && !std::is_copy_constructible_v<Verbs>
    && !std::is_copy_assignable_v<Verbs> && std::is_nothrow_destructible_v<Verbs> && sizeof(Verbs) == sizeof(void *);

static_assert(OWNS_ITS_HANDLE_LIKE_A_VALUE<CompletionQueue>,
              "the completion queue is one owning pointer, movable, never copied, never throwing on destroy");
static_assert(OWNS_ITS_HANDLE_LIKE_A_VALUE<UDQueuePair>, "the UD pair is one owning pointer");
static_assert(OWNS_ITS_HANDLE_LIKE_A_VALUE<UCQueuePair>, "the UC pair is one owning pointer");
static_assert(OWNS_ITS_HANDLE_LIKE_A_VALUE<RCQueuePair>, "the RC pair is one owning pointer");

TEST(RdmaVerbsObjects, AnEmptyQueueOrPairOwnsNothing) {
  const CompletionQueue queue{};
  EXPECT_EQ(queue.get(), nullptr);
  EXPECT_EQ(queue.channel(), nullptr);
  EXPECT_EQ(queue.channel_fd(), -1) << "no queue, no channel: the loop would spin";

  const UDQueuePair datagram_pair{};
  const UCQueuePair connected_pair{};
  const RCQueuePair reliable_pair{};
  EXPECT_EQ(datagram_pair.get(), nullptr);
  EXPECT_EQ(connected_pair.get(), nullptr);
  EXPECT_EQ(reliable_pair.get(), nullptr);
}

TEST(RdmaVerbsObjects, AMovedFromEmptyPairStaysEmptyAndTheMovedToIsEmptyToo) {
  UDQueuePair source;
  const UDQueuePair destination(std::move(source));
  EXPECT_EQ(source.get(), nullptr);  // NOLINT(clang-analyzer-cplusplus.Move): the moved-from state is the point
  EXPECT_EQ(destination.get(), nullptr);
}
