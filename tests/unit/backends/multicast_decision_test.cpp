// The multicast group as a cluster-wide decision. Every node reads the same
// records, so every node decides alike: the group only if every node's port is
// an active Ethernet port. Otherwise every node runs the unicast fan-out and
// names the nodes that lack the port. A pure function over the records' flags.
#include "backends/rdma/multicast_decision.h"
#include "net/position.h"

#include <array>
#include <gtest/gtest.h>
#include <vector>

using namespace commpass;
using commpass::backends::rdma::decide_multicast;
using commpass::backends::rdma::PortReport;

TEST(MulticastDecision, OneNodeWithoutAnEthernetPortTurnsTheGroupOffForEveryone) {
  const std::array remotes{PortReport{.position = net::Position{0}, .ethernet_active = true},
                           PortReport{.position = net::Position{1}, .ethernet_active = false},
                           PortReport{.position = net::Position{3}, .ethernet_active = true}};
  const auto decision = decide_multicast(PortReport{.position = net::Position{2}, .ethernet_active = true}, remotes);
  EXPECT_FALSE(decision.group);
  EXPECT_EQ(decision.lacking, (std::vector<net::Position>{net::Position{1}}));
}

TEST(MulticastDecision, EveryNodeOnAnEthernetPortGetsTheGroup) {
  const std::array remotes{PortReport{.position = net::Position{1}, .ethernet_active = true},
                           PortReport{.position = net::Position{2}, .ethernet_active = true}};
  const auto decision = decide_multicast(PortReport{.position = net::Position{0}, .ethernet_active = true}, remotes);
  EXPECT_TRUE(decision.group);
  EXPECT_TRUE(decision.lacking.empty());
}

TEST(MulticastDecision, ThisNodeLackingThePortIsNamedToo) {
  const std::array remotes{PortReport{.position = net::Position{0}, .ethernet_active = true},
                           PortReport{.position = net::Position{2}, .ethernet_active = false}};
  const auto decision = decide_multicast(PortReport{.position = net::Position{1}, .ethernet_active = false}, remotes);
  EXPECT_FALSE(decision.group);
  EXPECT_EQ(decision.lacking, (std::vector<net::Position>{net::Position{1}, net::Position{2}}))
      << "sorted by position, self included";
}
