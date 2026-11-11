#pragma once

#include "net/address/ip_address.h"
#include "net/address/mac_address.h"
#include "net/address/rdma_address.h"
#include "system/nic/feature.h"
#include "system/nic/xdp_support.h"
#include "utils/error.h"

#include <cstdint>
#include <functional>
#include <ifaddrs.h>
#include <linux/ethtool.h>
#include <map>
#include <net/if.h>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

/*
 * A network interface as the library sees it (layer 3, system): its addresses, the RDMA port behind it, its XDP
 * support, its ethtool features and flow steering. It is described from the kernel and libibverbs for the
 * interface this node runs on, and rebuilt from a discovery record for a peer's. The backends and the facade read
 * it.
 */

namespace commpass::system {

/** The flow types ethtool's ntuple rules match (`ethtool -N ... flow-type`), as the kernel's constants. */
enum class FlowType : std::uint32_t {
  TCP_V4 = TCP_V4_FLOW,
  UDP_V4 = UDP_V4_FLOW,
  SCTP_V4 = SCTP_V4_FLOW,
  AH_V4 = AH_V4_FLOW,
  ESP_V4 = ESP_V4_FLOW,
  TCP_V6 = TCP_V6_FLOW,
  UDP_V6 = UDP_V6_FLOW,
  SCTP_V6 = SCTP_V6_FLOW,
  AH_V6 = AH_V6_FLOW,
  ESP_V6 = ESP_V6_FLOW,
  IP_USER = IP_USER_FLOW,
  IPV4 = IPV4_FLOW,
  IPV6 = IPV6_FLOW,
  ETHERNET = ETHER_FLOW,
};

/**
 * One network interface and what the library reads about it: the MAC and IPv4 addresses, the RDMA port, the XDP
 * attach mode it takes, the ethtool features. A local interface is described from the host. A remote one is a
 * peer's, built from its discovery record (`remote()`, then the backends' capability hooks). It has no index, no
 * name and no features, and the calls that need the host throw on it.
 *
 * \par Example
 * \code{.cpp}
 * #include <commpass.h>
 * #include <iostream>
 *
 * using namespace commpass::system;
 *
 * int main() {
 *  NetworkInterface interface(1);
 *  std::cout << "Interface name: " << interface.name() << std::endl;
 *  std::cout << "MAC address: " << interface.mac().to_string() << std::endl;
 *  std::cout << "IP address: " << interface.default_ip().to_string() << std::endl;
 *  return 0;
 * }
 * \endcode
 */
class NetworkInterface {
 private:
  using FeaturesMap = std::map<std::string, nic::Feature, std::less<>>;

  /** True for the host's own interface, false for a peer's (\see remote). */
  bool m_local = true;

  /** The kernel's interface index; 0 on a remote. */
  int m_ifindex{};

  /**
   * The best XDP attach mode the interface takes: probed by the facade for the instance's interface, carried by the
   * record for a remote. Only the best mode is kept, since nothing reads the lesser ones.
   */
  system::XdpSupport m_xdp_support{system::XdpSupport::NONE};

  /** Whether `set_xdp_support` ran: a local interface is probed lazily, a remote one carries its record's word. */
  bool m_xdp_probed{false};

  net::MacAddress m_mac;

  /** The interface's IPv4 addresses, the first one the default (`default_ip`). */
  std::vector<net::IpAddress> m_ips;
  int m_default_ip_index = 0;

  /**
   * The RDMA port of the interface: the one the netdev-to-port rule chose (`nic::choose_rdma_port`). One element at
   * most on a local interface, and the record's one on a remote.
   */
  std::vector<net::RdmaPort> m_rdma_ports;
  int m_default_port_index = 0;

  std::string m_rdma_name;

  /**
   * Whether the chosen RDMA device supports one-sided atomics. `discover_rdma_ports()` fills it from
   * `ibv_query_device().atomic_cap`. The discovery record carries it, so every node sees the same value for every
   * peer.
   */
  bool m_rdma_atomic{false};

  /**
   * Whether the default RDMA port is an active Ethernet (RoCE) port of a hardware device: what the hardware multicast
   * group needs. Recorded here, carried by the RDMA capability blob, read by the multicast decision.
   */
  bool m_ethernet_active{false};

  /** Whether the default RDMA port's link layer is Ethernet (RoCE, hardware or software) rather than InfiniBand: the
   * fabric a record line names. Local only: probed, not carried. */
  bool m_rdma_ethernet{false};

  /** The ethtool features by name; empty on a remote. */
  FeaturesMap m_features;

  /**
   * Read the MAC and the IPv4 addresses from the kernel's `getifaddrs`.
   * \throws `EnvironmentError` (`no-interface`) when `getifaddrs` fails.
   */
  void discover_addresses();

  /**
   * Find the RDMA port behind this interface. Every port of every libibverbs device is described (its GIDs, its link
   * layer, its state, whether its device sits on this interface's PCI function). The netdev-to-port rule
   * (`nic::choose_rdma_port`) keeps one, with its device's name and atomic capability. Nothing when no port matches or
   * no RDMA device exists.
   */
  void discover_rdma_ports();

  /**
   * Read the ethtool features (`ethtool -k`): the feature strings and their bitmap, through three ioctls (the count
   * of strings, the strings, the bitmap).
   * \throws `EnvironmentError` (`interface-query`) when an ioctl is refused.
   * \throws `EnvironmentError` (`allocation`) when the memory of a request cannot be allocated.
   */
  void discover_features();

  /**
   * Refuses a call that needs the host on a peer's interface. `action` is the refused action with its preposition
   * (`get MTU of`): the message reads "Cannot get MTU of remote interface".
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   */
  void require_local(std::string_view action) const;

  /** Set the MAC address: the one the kernel reports for a local interface, the one in the record while `remote`
   * builds a peer's. \throws `LogicError` (`remote-interface`) when the interface is a peer's, already built. */
  void set_mac(const net::MacAddress &address);

  /** Add an IPv4 address after those recorded: the first added is the default (\see default_ip).
   * \throws `LogicError` (`remote-interface`) when the interface is a peer's, already built. */
  void add_ip(const net::IpAddress &address);

  /**
   * Checks that the interface index is positive and names an interface of the host (`if_indextoname`).
   * \throws `EnvironmentError` (`no-interface`) when it is not, or names none.
   */
  void assert_valid_ifindex() const;

  NetworkInterface() = default;

 public:
  /**
   * The interface with index `ifindex`, described: the addresses, the RDMA port, the features (no privilege needed).
   * \throws `EnvironmentError` (`no-interface`) when the index names no interface, or the addresses cannot be listed.
   * \throws `EnvironmentError` (`interface-query`) when the kernel refuses an ethtool query of the features.
   */
  explicit NetworkInterface(int ifindex);

  /**
   * The interface named `ifname`, described as `NetworkInterface(int)` describes one.
   * \throws `EnvironmentError` (`no-interface`) when the host has no interface with that name; the message names it.
   */
  explicit NetworkInterface(const std::string &ifname);
  NetworkInterface(const NetworkInterface &) = delete;
  NetworkInterface &operator=(const NetworkInterface &) = delete;

  /** Every member is movable (the facade holds the dispatcher), so both are the defaults. */
  NetworkInterface(NetworkInterface &&other) noexcept = default;
  NetworkInterface &operator=(NetworkInterface &&other) noexcept = default;

  /**
   * A remote interface, as the discovery record describes it: the MAC, the default IP and the XDP support. No index
   * (meaningful on the peer's host only), no name, no features. The RDMA port and flags come from the RDMA capability
   * blob (`add_rdma_port`, `set_rdma_atomic`, `set_ethernet_active`).
   */
  [[nodiscard]] static NetworkInterface remote(const net::MacAddress &mac, const net::IpAddress &address,
                                               system::XdpSupport xdp_support);

  /** Record an RDMA port: the local probe, or the RDMA capability blob of a remote's record. */
  void add_rdma_port(const net::RdmaPort &port);

  /** Record the one-sided atomic capability a remote's RDMA blob advertises (local: probed). */
  void set_rdma_atomic(bool supported) noexcept { m_rdma_atomic = supported; }

  /** Record whether the default RDMA port is an active Ethernet port (a remote's RDMA blob; local: probed). */
  void set_ethernet_active(bool active) noexcept { m_ethernet_active = active; }

  /** Whether the default RDMA port is an active Ethernet (RoCE) port of a hardware device. A software device
   * (soft-RoCE, soft-iWARP) has no hardware multicast group and reads false (`nic::is_software_rdma_device`). \see
   * set_ethernet_active */
  [[nodiscard]] bool is_ethernet_active() const noexcept { return m_ethernet_active; }

  /** Record the default RDMA port's link layer (local: probed). */
  void set_rdma_ethernet(bool ethernet) noexcept { m_rdma_ethernet = ethernet; }

  /** Whether the default RDMA port's link layer is Ethernet (RoCE, a software device included) rather than InfiniBand:
   * the fabric, as a record line names it. Distinct from `is_ethernet_active`, the hardware multicast flag. */
  [[nodiscard]] bool is_rdma_ethernet() const noexcept { return m_rdma_ethernet; }

  /** The kernel's interface index; 0 on a remote (meaningful on its host only). */
  [[nodiscard]] int ifindex() const noexcept { return m_ifindex; }

  /**
   * The interface's name, looked up from the index each time (a rename shows).
   * \throws `EnvironmentError` (`no-interface`) when the interface is a remote one (the record carries no name) or the
   *         host lost the index.
   */
  [[nodiscard]] std::string name() const;

  /** Whether an RDMA port is behind the interface (local: the rule chose one; remote: the record's RDMA blob had one).
   */
  [[nodiscard]] bool is_rdma_supported() const noexcept { return !m_rdma_ports.empty(); }

  /**
   * Whether the chosen RDMA device supports one-sided atomics (CAS, FAA): its `ibv_query_device().atomic_cap` is not
   * `IBV_ATOMIC_NONE`. The discovery record carries it, so every node decides on the same value.
   */
  [[nodiscard]] bool is_rdma_atomic_supported() const noexcept { return m_rdma_atomic; }

  /** Whether the interface takes an XDP program in some mode (\see xdp_support). */
  [[nodiscard]] bool is_xdp_supported() const noexcept { return xdp_support() != system::XdpSupport::NONE; }

  /** The best XDP attach mode this interface takes: probed by the facade (local), carried by the record (remote).
   * NONE while unknown (\see xdp_probed). */
  [[nodiscard]] system::XdpSupport xdp_support() const noexcept { return m_xdp_support; }

  /**
   * Whether the XDP support is known: probed (local; the facade probes when a decision needs it) or read from the
   * record (remote). `xdp_support()` is NONE while unknown.
   */
  [[nodiscard]] bool xdp_probed() const noexcept { return m_xdp_probed; }

  /**
   * Record the probed XDP support (the facade, once a decision needs it: only the instance's interface is probed,
   * not every interface of the host).
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   */
  void set_xdp_support(system::XdpSupport support);

  [[nodiscard]] const std::string &rdma_device_name() const noexcept { return m_rdma_name; }

  [[nodiscard]] const net::MacAddress &mac() const noexcept { return m_mac; }

  [[nodiscard]] const std::vector<net::IpAddress> &ips() const noexcept { return m_ips; }

  /**
   * The interface's IPv4 address: the first the kernel lists (local), the record's (remote).
   * \throws `EnvironmentError` (`no-interface`) when it has none.
   */
  [[nodiscard]] const net::IpAddress &default_ip() const {
    if (m_ips.empty()) {
      throw EnvironmentError(ErrorCode::NO_INTERFACE, "No IP addresses");
    }
    return m_ips[m_default_ip_index];
  }

  /** The RDMA ports recorded: one at most (the rule's choice, or the record's). */
  [[nodiscard]] const std::vector<net::RdmaPort> &rdma_ports() const noexcept { return m_rdma_ports; }

  /** The RDMA port behind the interface. \throws `EnvironmentError` (`no-rdma-port`) when there is none. */
  [[nodiscard]] const net::RdmaPort &default_rdma_port() const {
    if (m_rdma_ports.empty()) {
      throw EnvironmentError(ErrorCode::NO_RDMA_PORT, "No RDMA ports");
    }
    return m_rdma_ports[m_default_port_index];
  }

  /**
   * The RDMA port's default GID. \throws `EnvironmentError` (`no-rdma-port`) when there is no port, or when the port
   * advertises no GID (a foreign record's: the library's own discovery always keeps one).
   */
  [[nodiscard]] const net::GidAddress &default_gid() const {
    const net::RdmaPort &port = default_rdma_port();
    if (!port.gid().has_value()) {
      throw EnvironmentError(ErrorCode::NO_RDMA_PORT, "The RDMA port advertises no GID");
    }
    return *port.gid();
  }

  /** Whether this is the host's own interface (described) or a peer's (from a record). */
  [[nodiscard]] bool local() const noexcept { return m_local; }

  /** A copy of the interface's ethtool features, by name (`ethtool -k`); empty on a remote. */
  [[nodiscard]] FeaturesMap features() const noexcept { return m_features; }

  /** The feature of the given type, or nothing when the driver lists none under that name. */
  [[nodiscard]] std::optional<nic::Feature> feature(const nic::Feature::Type type) const noexcept {
    const std::string_view type_name = type.to_string();
    const auto found = m_features.find(type_name);
    if (found != m_features.end()) {
      return found->second;
    }
    return std::nullopt;
  }

  /**
   * Switches a feature of the interface on or off, as `ethtool -K` does. The driver must list the feature
   * (\see feature): `std::map::at` throws `std::out_of_range` on one it does not.
   * \param type the feature
   * \param active whether to enable it
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   * \throws `EnvironmentError` (`interface-query`) when the feature is not available on the NIC, or the kernel
   *         refuses the change.
   * \throws `EnvironmentError` (`allocation`) when the memory of the request cannot be allocated.
   */
  void set_feature(nic::Feature::Type type, bool active);

  /**
   * Installs an ntuple rule that steers a flow to one RX queue, as `ethtool -N` does. It switches the ntuple
   * filters on first when they are off.
   * \param flow_type the flow type; `value` and `mask` must be of its shape
   * \param value the header fields the rule matches
   * \param mask the mask over `value`
   * \param action the RX queue the flow goes to
   * \return the location the driver placed the rule at (location 0 is asked for), or nothing when the NIC has no
   *         ntuple filters.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   * \throws `EnvironmentError` (`interface-query`) when the kernel refuses the rule.
   */
  [[nodiscard]] std::optional<unsigned> add_ntuple(FlowType flow_type, union ethtool_flow_union value,
                                                   union ethtool_flow_union mask, int action);

  /**
   * Remove the ntuple rule at `location` (`ETHTOOL_SRXCLSRLDEL`, `ethtool -N <if> delete <location>`). A datagram
   * backend removes its steering rule with it at destruction.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   * \throws `EnvironmentError` (`interface-query`) when the kernel refuses.
   */
  void remove_ntuple(unsigned location) const;

  /**
   * The action (the RX queue) of the ntuple rule at `location`; nullopt when the rule drops, or cannot be read.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   */
  [[nodiscard]] std::optional<unsigned> ntuple_rule_action(unsigned location) const;

  /**
   * The ntuple rules installed on the NIC (`ETHTOOL_GRXCLSRLCNT`), or nothing when it has no ntuple filters.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   * \throws `EnvironmentError` (`interface-query`) when the kernel refuses the count.
   */
  [[nodiscard]] std::optional<unsigned> ntuple_rule_count() const;

  /**
   * The RX queues the NIC uses: the combined channel count, else the rx count, else 1 for a device without channel
   * information (ETHTOOL_GCHANNELS unsupported: a single queue).
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   */
  [[nodiscard]] unsigned rx_queue_count() const;

  /**
   * The interface's MTU (SIOCGIFMTU): the ceiling of an IP packet on it, which the AF_XDP backend turns into its
   * payload limit.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one (the record does not carry it).
   * \throws `EnvironmentError` (`interface-query`) when the ioctl is refused.
   */
  [[nodiscard]] unsigned mtu() const;

  /**
   * The interface's kernel driver (ETHTOOL_GDRVINFO: `mlx5_core`, `virtio_net` and the like), empty when the interface
   * has no driver info (the loopback). What the AF_XDP kernel rule keys on.
   * \throws `LogicError` (`remote-interface`) when the interface is a remote one.
   */
  [[nodiscard]] std::string driver() const;
};

}  // namespace commpass::system
