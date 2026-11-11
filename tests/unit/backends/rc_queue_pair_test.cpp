// The one-sided depth of an RC pair is bounded by the device's limits, each on the side it governs, as
// `ibv_query_device(3)` documents. The requester's depth is max_rd_atomic, what this pair may initiate, and
// max_qp_init_rd_atom bounds it. The responder's depth is max_dest_rd_atomic, what it may serve, and max_qp_rd_atom
// bounds it. Reading the two the other way round is inert while both limits are above the ring's depth, and wrong on
// a device where they differ around it.
#include "backends/rdma/queue_pair/rc_queue_pair.h"

#include <gtest/gtest.h>

using commpass::backends::rdma::RCQueuePair;

TEST(RcQueuePair, TheOneSidedDepthsAreBoundedByTheRightDeviceLimits) {
  // (max_qp_rd_atom, max_qp_init_rd_atom, wanted) -> {responder, requester}
  const auto both_above = RCQueuePair::one_sided_depths(16, 16, 4);
  EXPECT_EQ(both_above.responder, 4);
  EXPECT_EQ(both_above.requester, 4);

  const auto requester_bound = RCQueuePair::one_sided_depths(8, 2, 4);
  EXPECT_EQ(requester_bound.requester, 2) << "max_qp_init_rd_atom bounds what this pair may initiate";
  EXPECT_EQ(requester_bound.responder, 4);

  const auto responder_bound = RCQueuePair::one_sided_depths(2, 8, 4);
  EXPECT_EQ(responder_bound.responder, 2) << "max_qp_rd_atom bounds what this pair may serve";
  EXPECT_EQ(responder_bound.requester, 4);

  const auto unknown = RCQueuePair::one_sided_depths(0, 0, 4);  // a device that reports no limit is not bounded
  EXPECT_EQ(unknown.responder, 4);
  EXPECT_EQ(unknown.requester, 4);
}

// A software RDMA device (soft-RoCE, soft-iWARP) runs the per-peer pairs on a retry policy that is patient but finite.
// Patient: its responder stalls for milliseconds after a heavy load. The fail-fast budget (two attempts of ~1 ms) reads
// such a stall as a dead peer, and the engine's crash-stop marks the peer for the run. Finite: soft-RoCE retries
// forever on the retry count 7 (the loopback pair's count, whose destination cannot die), so a peer over it would
// never be found dead. A hardware device keeps the fail-fast retry policy, since there a peer really can be dead and
// the caller blocks.
TEST(RcQueuePair, ThePerPeerRetryPolicyIsPatientButFiniteOnASoftwareDeviceAndFailFastOnHardware) {
  const RCQueuePair::RetryPolicy software = RCQueuePair::retry_policy_for(true);
  EXPECT_EQ(software, RCQueuePair::SOFTWARE_PEER);
  EXPECT_EQ(software.timeout, RCQueuePair::PATIENT_TIMEOUT) << "an attempt outlasts the responder's stall";
  EXPECT_LT(software.retry_cnt, RCQueuePair::INFINITE_RETRIES)
      << "a dead peer still errors out: 7 is forever on soft-RoCE";
  EXPECT_GE(software.retry_cnt, 3) << "several attempts: one stall is not a death";
  EXPECT_LT(software.rnr_retry, RCQueuePair::INFINITE_RETRIES);

  const RCQueuePair::RetryPolicy hardware = RCQueuePair::retry_policy_for(false);
  EXPECT_EQ(hardware, RCQueuePair::FAIL_FAST);
  EXPECT_EQ(hardware.retry_cnt, RCQueuePair::FAILFAST_RETRY_COUNT);
  EXPECT_EQ(RCQueuePair::PATIENT.retry_cnt, RCQueuePair::INFINITE_RETRIES)
      << "the loopback pair's: its destination cannot die";
}
