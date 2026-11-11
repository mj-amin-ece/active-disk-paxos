#pragma once

#include <optional>
#include <span>
#include <string_view>

/*
 * The netdev-to-port rule (layer 3, system): which RDMA port of which device carries the cluster's network
 * interface. It is decided from the facts of every port as a pure function, so the rule is tested over a
 * fabricated port table. `NetworkInterface` gathers the facts through libibverbs and keeps the one port the rule
 * chooses.
 */

namespace commpass::system::nic {

/** What the netdev-to-port rule reads about one RDMA port. */
struct PortFacts {
  int port{0};                   ///< the port number (1-based, as verbs counts)
  bool active{false};            ///< `IBV_PORT_ACTIVE`
  bool ethernet{false};          ///< `IBV_LINK_LAYER_ETHERNET` (RoCE); false for InfiniBand
  bool gid_names_netdev{false};  ///< a GID of the port carries the cluster interface's ifindex (`ndev_ifindex`)
  bool pci_colocated{false};     ///< the device sits on the cluster interface's PCI function
};

/** The rule that chose a port, for the INFO line. */
inline constexpr std::string_view RULE_GID_NAMES_NETDEV = "gid names the netdev";
inline constexpr std::string_view RULE_PCI_FUNCTION = "PCI function, InfiniBand under IPoIB";

/** The device-name prefixes of the kernel's software RDMA drivers: soft-RoCE (`rxe`) and soft-iWARP (`siw`). */
inline constexpr std::string_view SOFT_ROCE_PREFIX = "rxe";
inline constexpr std::string_view SOFT_IWARP_PREFIX = "siw";

/**
 * Whether `device` is a software RDMA device (soft-RoCE, soft-iWARP). Its active Ethernet port has no hardware
 * multicast group, so the multicast decision reads it as no such port. Every node of a cluster over it then takes
 * the unicast fan-out: on a soft-RoCE device (`rxe`) a multicast group builds and delivers nothing.
 */
[[nodiscard]] inline bool is_software_rdma_device(std::string_view device) noexcept {
  return device.starts_with(SOFT_ROCE_PREFIX) || device.starts_with(SOFT_IWARP_PREFIX);
}

/** The port the rule chose and the rule that chose it. */
struct ChosenPort {
  int port{0};
  std::string_view rule;
};

/**
 * The port follows the netdev: the first port whose GID table names the cluster interface, an active one before an
 * inactive one. Else, only when no GID names the netdev (an InfiniBand port under an IPoIB interface, whose GIDs
 * name no netdev), the first active InfiniBand port on the netdev's PCI function. Else nothing. `facts` is in the
 * device order verbs lists. The GID match comes before the PCI function. On a VPI card the InfiniBand port would
 * otherwise win by PCI function over the Ethernet port its GIDs name. A cluster on the Ethernet netdev would then
 * run on the InfiniBand port.
 */
[[nodiscard]] std::optional<ChosenPort> choose_rdma_port(std::span<const PortFacts> facts) noexcept;

}  // namespace commpass::system::nic
