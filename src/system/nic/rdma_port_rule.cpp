#include "system/nic/rdma_port_rule.h"

/*
 * The netdev-to-port rule (layer 3, system), as the header states it: a pure function over the ports' facts.
 */

namespace commpass::system::nic {

std::optional<ChosenPort> choose_rdma_port(std::span<const PortFacts> facts) noexcept {
  // Rule 1: a port whose GID table names the netdev, an active one first; an inactive one only when none is active.
  const PortFacts *named_but_inactive = nullptr;
  for (const PortFacts &port : facts) {
    if (!port.gid_names_netdev) {
      continue;
    }
    if (port.active) {
      return ChosenPort{.port = port.port, .rule = RULE_GID_NAMES_NETDEV};
    }
    if (named_but_inactive == nullptr) {
      named_but_inactive = &port;
    }
  }
  if (named_but_inactive != nullptr) {
    return ChosenPort{.port = named_but_inactive->port, .rule = RULE_GID_NAMES_NETDEV};
  }

  // Rule 2: no GID names the netdev (InfiniBand under IPoIB): the first active InfiniBand port on its PCI function.
  for (const PortFacts &port : facts) {
    if (port.active && !port.ethernet && port.pci_colocated) {
      return ChosenPort{.port = port.port, .rule = RULE_PCI_FUNCTION};
    }
  }
  return std::nullopt;
}

}  // namespace commpass::system::nic
