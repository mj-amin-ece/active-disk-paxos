#include "commpass.h"
#include "peers.h"
#include "privilege.h"
#include "runtime/actions/quorum.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <array>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unistd.h>

using namespace commpass;

// The position is assigned from the sorted peer list before discovery. A remote is placed at its endpoint's
// position, self included in the numbering.
TEST(ClusterPosition, PositionsComeFromTheListNotFromDiscoveryOrder) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster(std::string("lo"));
  // Self is 127.0.0.1:13254: the loopback's address and the default port.
  test_support::assign_positions(cluster, {{.name = "c", .ip = "10.0.0.3"}, {.name = "a", .ip = "10.0.0.1"}});
  EXPECT_EQ(cluster.size(), 3U);
  EXPECT_EQ(cluster.self(), net::Position{2}) << "127.0.0.1 sorts after 10.0.0.x";
  EXPECT_EQ(cluster.position("a"), net::Position{0});
  EXPECT_EQ(cluster.position("c"), net::Position{1});

  // Discovered in the opposite order: the positions do not move.
  cluster.add_remote(test_support::make_remote({.name = "c", .ip = "10.0.0.3"}));
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1"}));
  EXPECT_EQ(cluster.remote(net::Position{0}).name(), "a");
  EXPECT_EQ(cluster.remote(net::Position{1}).name(), "c");
  EXPECT_EQ(cluster.remotes()[0].position(), net::Position{0});
  EXPECT_EQ(cluster.remotes()[1].position(), net::Position{1});
  EXPECT_EQ(cluster.discovered_position(net::IpAddress("10.0.0.3"), constants::DEFAULT_PORT), net::Position{1});
  EXPECT_FALSE(cluster.discovered_position(net::IpAddress("10.0.0.9"), constants::DEFAULT_PORT).has_value());
  EXPECT_EQ(cluster.peers(), (std::vector<net::Position>{net::Position{0}, net::Position{1}}));
}

TEST(ClusterPosition, SelfAndUnknownPositionsAreRefusedByName) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster, {{.name = "a", .ip = "10.0.0.1"}});

  EXPECT_THROW((void) cluster.remote(cluster.self()), commpass::LogicError);
  EXPECT_THROW((void) cluster.remote(net::Position{5}), commpass::LogicError);
  EXPECT_EQ(cluster.find_remote(net::Position{0}), nullptr) << "not discovered yet";
  EXPECT_THROW(cluster.add_remote(test_support::make_remote({.name = "x", .ip = "10.0.0.7"})), commpass::LogicError)
      << "not in the list";
  EXPECT_THROW(cluster.assign_positions({}), commpass::LogicError) << "assigned once";
}

TEST(ClusterPosition, TwoProcessesOnOneHostHaveDistinctPositions) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(
      cluster, {{.name = "p1", .ip = "10.3.4.1", .port = 13300}, {.name = "p2", .ip = "10.3.4.1", .port = 13301}});
  EXPECT_EQ(cluster.position("p1"), net::Position{0});
  EXPECT_EQ(cluster.position("p2"), net::Position{1});

  cluster.add_remote(test_support::make_remote({.name = "p2", .ip = "10.3.4.1", .port = 13301}));
  cluster.add_remote(test_support::make_remote({.name = "p1", .ip = "10.3.4.1", .port = 13300}));
  EXPECT_EQ(cluster.discovered_position(net::IpAddress("10.3.4.1"), 13300), net::Position{0});
  EXPECT_EQ(cluster.discovered_position(net::IpAddress("10.3.4.1"), 13301), net::Position{1});
}

// The quorum tally is indexed by position and sized by the cluster, self's slot included (a vote never arrives
// from self).
TEST(ClusterPosition, TheQuorumTallyIsKeyedByPosition) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  struct Vote {
    std::uint32_t value;
  };

  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster, {{.name = "a", .ip = "10.0.0.1"}, {.name = "b", .ip = "10.0.0.2"}});
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1"}));
  cluster.add_remote(test_support::make_remote({.name = "b", .ip = "10.0.0.2"}));

  std::size_t fired = 0;
  actions::Quorum quorum(utils::TypeTag<Vote>{}, 2, cluster, std::true_type{}, [&](net::Position, Vote &) { ++fired; });
  std::array<std::uint8_t, sizeof(Vote)> bytes{};
  const auto offer = [&](const system::RemoteSystem &from) {
    net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(bytes.data(), bytes.size()), 0);
    net::Frame<> frame(from.position(), std::move(packet));
    quorum.execute(frame);
  };

  offer(cluster.remote(net::Position{0}));
  offer(cluster.remote(net::Position{0}));  // the same voter twice counts once
  EXPECT_EQ(fired, 0U);
  offer(cluster.remote(net::Position{1}));
  EXPECT_EQ(fired, 1U);
}

// The cluster holds one remote per position. A second remote resolving to an occupied position throws `LogicError`
// (`internal`) and is not inserted beside the first. Inserted, it would leave `find_remote` on the first and the
// endpoint index on the second.
TEST(ClusterPosition, ASecondRemoteAtAnOccupiedPositionIsRefused) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster, {{.name = "a", .ip = "10.0.0.1"}, {.name = "b", .ip = "10.0.0.2"}});
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1"}));

  EXPECT_THROW(cluster.add_remote(test_support::make_remote({.name = "a-again", .ip = "10.0.0.1"})),
               commpass::LogicError);
  ASSERT_EQ(cluster.remotes().size(), 1U);
  EXPECT_EQ(cluster.remote(net::Position{0}).name(), "a");
  EXPECT_EQ(cluster.discovered_position(net::IpAddress("10.0.0.1"), constants::DEFAULT_PORT), net::Position{0});

  EXPECT_NO_THROW(cluster.add_remote(test_support::make_remote({.name = "b", .ip = "10.0.0.2"})));
  EXPECT_EQ(cluster.remotes().size(), 2U);
}
