// The verbs objects on a device. A queue pair may be moved during setup: a vector of pairs reallocates while the
// device already holds the pair's handle. The move leaves the moved-from object owning nothing and the moved-to
// usable, and the destroy of either logs nothing. Runs on the test interface's device, a Soft-RoCE one or a NIC's,
// and skips without one.
#include "backends/rdma/completion_queue.h"
#include "backends/rdma/ibutils.h"
#include "backends/rdma/queue_pair/ud_queue_pair.h"
#include "rdma_rig.h"
#include "system/nic/network_interface.h"

#include <gtest/gtest.h>
#include <infiniband/verbs.h>
#include <memory>
#include <string>
#include <unistd.h>
#include <utility>

using namespace commpass;
using backends::rdma::CompletionQueue;
using backends::rdma::UDQueuePair;

TEST(RdmaVerbsObjects, AMovedFromPairOwnsNothingAndTheMovedToIsUsable) {
  if (geteuid() != 0 || test_support::rdma_test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }
  const system::NetworkInterface interface(test_support::rdma_test_iface());
  if (!interface.is_rdma_supported()) {
    GTEST_SKIP() << "no RDMA device on " << interface.name();
  }

  testing::internal::CaptureStdout();
  {
    const auto device = backends::rdma::open_device(interface.rdma_device_name());
    const std::unique_ptr<ibv_pd, decltype(&ibv_dealloc_pd)> domain(ibv_alloc_pd(device.get()), ibv_dealloc_pd);
    ASSERT_NE(domain, nullptr);
    CompletionQueue queue = CompletionQueue::create(device.get(), 16);
    ASSERT_NE(queue.get(), nullptr);
    UDQueuePair built = UDQueuePair::create(domain.get(), queue, queue, 16, 16);
    ibv_qp *const handle = built.get();
    ASSERT_NE(handle, nullptr);

    UDQueuePair moved_to(std::move(built));
    EXPECT_EQ(built.get(), nullptr) << "the moved-from pair owns nothing";  // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(moved_to.get(), handle) << "the moved-to pair holds the device's handle";
    EXPECT_NO_THROW(moved_to.init(interface.default_rdma_port().port_index()))
        << "the moved-to pair transitions like the original";

    CompletionQueue queue_moved_to(std::move(queue));
    EXPECT_EQ(queue.get(), nullptr);  // NOLINT(bugprone-use-after-move)
    EXPECT_NE(queue_moved_to.get(), nullptr);

    // The pair goes before the queue it is attached to: a queue with a pair still attached refuses to destroy
    // (EBUSY), which the deleter logs. The queue's moved-to object is declared last here, so it would be destroyed
    // first. The holders declare their queues before their pairs.
    moved_to = UDQueuePair{};
    EXPECT_EQ(moved_to.get(), nullptr) << "assigning an empty pair destroyed the owned one";
  }

  const std::string captured = testing::internal::GetCapturedStdout();
  EXPECT_EQ(captured.find("failed"), std::string::npos) << "a destroy logged a failure: " << captured;
}
