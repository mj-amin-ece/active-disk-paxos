#include "backends/rdma/ibutils.h"

#include <gtest/gtest.h>
#include <infiniband/verbs.h>

using namespace commpass::backends::rdma;

TEST(RdmaMtu, EnumToBytes) {
  EXPECT_EQ(mtu_bytes(IBV_MTU_256), 256U);
  EXPECT_EQ(mtu_bytes(IBV_MTU_1024), 1024U);
  EXPECT_EQ(mtu_bytes(IBV_MTU_4096), 4096U);
}

// The multicast channel's payload limit follows the port's active MTU: a
// 1024-byte port gives 984 bytes, the MTU less the 40-byte GRH.
TEST(RdmaMtu, TheUdPayloadLimitIsTheActiveMtuLessTheGrh) {
  EXPECT_EQ(ud_payload_limit(IBV_MTU_1024), 984U);
  EXPECT_EQ(ud_payload_limit(IBV_MTU_4096), 4056U);
}

// A down port reports an active MTU of 0, which `mtu_bytes` would shift by -1
// (undefined behaviour), so a value outside the enum falls back.
TEST(RdmaMtu, AnActiveMtuOutsideTheEnumFallsBack) {
  EXPECT_EQ(checked_mtu(0, IBV_MTU_1024), IBV_MTU_1024);
  EXPECT_EQ(checked_mtu(7, IBV_MTU_256), IBV_MTU_256);
  EXPECT_EQ(checked_mtu(static_cast<int>(IBV_MTU_4096), IBV_MTU_256), IBV_MTU_4096);
}
