#include "backends/rdma/multicast_decision.h"

#include <algorithm>

/*
 * The one rule of the decision (layer 7, backends/rdma): a group only if the port of this node and every peer's are
 * active Ethernet ports. The nodes that are not, in position order, for the INFO line.
 */

namespace commpass::backends::rdma {

MulticastDecision decide_multicast(PortReport self, std::span<const PortReport> remotes) {
  MulticastDecision decision{.group = true, .lacking = {}};
  if (!self.ethernet_active) {
    decision.group = false;
    decision.lacking.push_back(self.position);
  }
  for (const PortReport &remote : remotes) {
    if (!remote.ethernet_active) {
      decision.group = false;
      decision.lacking.push_back(remote.position);
    }
  }
  std::ranges::sort(decision.lacking, {}, &net::Position::value);
  return decision;
}

}  // namespace commpass::backends::rdma
