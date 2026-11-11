// The arena's receive and send areas are a memory region with local access only. The passive area is its own
// region with remote access, and the key the handshake advertises is the passive area's. So a peer cannot write
// into this node's receive buffers.
#include "backends/rdma/backend.h"
#include "mem/buffer.h"
#include "net/packet.h"
#include "rdma_access.h"
#include "rdma_rig.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <infiniband/verbs.h>

using namespace commpass;
using namespace std::chrono_literals;

// The write goes over the read channel's RC pair. A UC requester is never told of a remote access error. The
// responder's pair goes to the error state, and the requester's send completes as a success. An RC requester gets
// IBV_WC_REM_ACCESS_ERR. The region's key is the same whichever pair carries the verb.
TEST(PassiveRegion, TheAdvertisedKeyCoversThePassiveAreaAlone) {
  auto rig = test_support::RdmaRig::make(13575, 13576);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (rig->plane == nullptr || !rig->plane->supported()) {
    GTEST_SKIP() << "no RC pairs without the one-sided plane on " << test_support::rdma_test_iface();
  }

  auto &backend = dynamic_cast<backends::rdma::Backend &>(rig->a.backend());
  const auto [rkey, passive_address] = test_support::RdmaAccess::remote_passive_info(backend, rig->b_position, 0);

  // A write into a passive slot completes with success: the path of `RemoteMemory::write`.
  auto packet = backend.create_packet(rig->b_position, 8);
  ASSERT_TRUE(test_support::RdmaAccess::raw_rc_write(backend, rig->b_position, passive_address, rkey,
                                                     packet.buffer().slice(packet.header_bytes(), 8)));
  EXPECT_EQ(test_support::RdmaAccess::await_rc_write_status(backend, 2s), IBV_WC_SUCCESS);

  // A write into the peer's receive area with the same key: the NIC refuses it.
  const std::uintptr_t receive_address =
      test_support::RdmaAccess::remote_receive_area_address(backend, rig->b_position);
  auto second_packet = backend.create_packet(rig->b_position, 8);
  ASSERT_TRUE(test_support::RdmaAccess::raw_rc_write(backend, rig->b_position, receive_address, rkey,
                                                     second_packet.buffer().slice(second_packet.header_bytes(), 8)));
  EXPECT_EQ(test_support::RdmaAccess::await_rc_write_status(backend, 2s), IBV_WC_REM_ACCESS_ERR)
      << "the advertised key covers more than the passive area";

  rig->finish_after_error();  // the RC pair is in the error state: no Quit can cross it
}
