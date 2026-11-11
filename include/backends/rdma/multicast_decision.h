#pragma once

#include "net/position.h"

#include <span>
#include <vector>

/*
 * The multicast group's cluster-wide decision (layer 7, backends/rdma): whether every node's port can take a
 * hardware group, read from the discovery records so that every node decides alike. A pure function the backend's
 * constructor calls and a unit test pins.
 */

namespace commpass::backends::rdma {

/** One node's word on its port, from its discovery record's RDMA blob (self: from its own interface). */
struct PortReport {
  net::Position position;
  bool ethernet_active{false};  ///< the port the node's queue pairs use is an active Ethernet (RoCE) port, where a
                                ///< group needs no subnet-manager join
};

/** What the cluster decided: a group, or the unicast fan-out with the nodes that ruled it out named. */
struct MulticastDecision {
  bool group{false};  ///< every node's port takes a group: build the channel

  /** The nodes whose port does not take a group, by position (self included), for the INFO line. */
  std::vector<net::Position> lacking;
};

/**
 * The multicast group is a cluster-wide decision: every node reads the same records, so every node decides alike.
 * The group only if every node's port is an active Ethernet port, else every node runs the unicast fan-out. Decided
 * per node, some nodes would have a group and others the loop.
 */
[[nodiscard]] MulticastDecision decide_multicast(PortReport self, std::span<const PortReport> remotes);

}  // namespace commpass::backends::rdma
