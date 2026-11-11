#include "peers.h"

#include <gtest/gtest.h>

using namespace commpass;

// A test builds a RemoteSystem through one builder, in the serializer's own field order. It is the only place that
// knows the record's layout besides the layout pin (tests/unit/discovery/record_test.cpp). Bytes written at
// hand-computed offsets in each test would break on every layout change.
TEST(PeersBuilder, RoundTripsTheFieldsATestNeeds) {
  const auto remote =
      test_support::make_remote({.name = "p1", .ip = "10.1.2.3", .port = 13301, .role = system::Role::CLIENT});
  EXPECT_EQ(remote.name(), "p1");
  EXPECT_EQ(remote.interface().default_ip().to_string(), "10.1.2.3");
  EXPECT_EQ(remote.port(), 13301);
  EXPECT_EQ(remote.role(), system::Role::CLIENT);
  EXPECT_FALSE(remote.is_af_xdp_supported());
  EXPECT_FALSE(remote.interface().is_rdma_supported());
}

TEST(PeersBuilder, DefaultsAreAMemberOnTheDefaultPort) {
  const auto remote = test_support::make_remote({.name = "p", .ip = "127.0.0.1"});
  EXPECT_EQ(remote.port(), constants::DEFAULT_PORT);
  EXPECT_EQ(remote.role(), system::Role::MEMBER);
}
