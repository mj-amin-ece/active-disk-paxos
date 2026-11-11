#include "backends/rdma/backend.h"
#include "backends/rdma/multicast.h"
#include "mem/arena_geometry.h"
#include "mem/buffered_arena.h"

#include <gtest/gtest.h>

using namespace commpass;
using backends::rdma::Backend;
using backends::rdma::MulticastChannel;

// The group's slots are the top half of the receive area, whatever the
// geometry says the area is (the depths follow `Options::arena`). Every repost
// path asks `receive_queue_of` with the layout's first group slot.
TEST(RdmaReceiveQueue, AGroupSlotGoesBackToTheGroupAndTheRestToTheSharedQueue) {
  const mem::ArenaGeometry geometry{};
  const std::size_t first = MulticastChannel::first_receive_slot_of(geometry);
  EXPECT_EQ(first, 2048U);

  EXPECT_EQ(Backend::receive_queue_of(first, true, first), Backend::ReceiveQueue::GROUP);
  EXPECT_EQ(Backend::receive_queue_of(geometry.receive_slots - 1, true, first), Backend::ReceiveQueue::GROUP);
  EXPECT_EQ(Backend::receive_queue_of(first - 1, true, first), Backend::ReceiveQueue::SHARED);
  EXPECT_EQ(Backend::receive_queue_of(0, true, first), Backend::ReceiveQueue::SHARED);
  EXPECT_EQ(Backend::receive_queue_of(first, false, first), Backend::ReceiveQueue::SHARED)
      << "without a group every slot is the shared queue's";
}

TEST(RdmaReceiveQueue, TheLayoutFollowsTheGeometry) {
  const mem::ArenaGeometry small{.receive_slots = 64, .send_slots = 8};
  EXPECT_EQ(MulticastChannel::receive_slots_of(small), 32U);
  EXPECT_EQ(MulticastChannel::first_receive_slot_of(small), 32U);
  EXPECT_EQ(Backend::receive_queue_of(31, true, 32), Backend::ReceiveQueue::SHARED);
  EXPECT_EQ(Backend::receive_queue_of(32, true, 32), Backend::ReceiveQueue::GROUP);
}

// The group's receive ring holds as many frames as the shared queue, and its send queue as many as the arena's SEND
// area. A smaller ring or queue is overrun once a protocol has that many requests outstanding over the group, and
// the clients' retransmissions then keep it overrun.
TEST(RdmaReceiveQueue, TheGroupsQueuesHoldAsManyFramesAsTheUnicastOnes) {
  const mem::ArenaGeometry geometry{};
  EXPECT_GE(MulticastChannel::receive_slots_of(geometry),
            geometry.receive_slots - MulticastChannel::receive_slots_of(geometry));
  EXPECT_GE(MulticastChannel::receive_slots_of(geometry), 1024U);
  EXPECT_EQ(MulticastChannel::send_wr_of(geometry), static_cast<std::size_t>(mem::BufferedArena::SEND_BUFFERS));
}
