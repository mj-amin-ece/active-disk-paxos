#include "system/nic/network_interface.h"

#include "net/socket.h"
#include "system/nic/rdma_port_rule.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <ifaddrs.h>
#include <infiniband/verbs.h>
#include <linux/ethtool.h>
#include <linux/if_packet.h>
#include <linux/sockios.h>
#include <memory>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <utility>
#include <vector>

/*
 * The interface's discovery and its ioctls (layer 3, system). The addresses come from `getifaddrs`, the RDMA port
 * from libibverbs through the netdev-to-port rule. The features, the flow steering, the queue count and the driver
 * come through ethtool. The MTU comes through an ioctl of its own (`SIOCGIFMTU`).
 */

namespace commpass::system {

namespace {
/**
 * The PCI device directory behind a sysfs symlink, canonical; empty when the link cannot be resolved. The link is
 * `/sys/class/net/<ifname>/device` or `/sys/class/infiniband/<ibdev>/device`; it resolves to a directory such as
 * `/sys/devices/pci.../0000:08:00.0`. An IB device and a netdev on the same PCI function belong to the same NIC. That
 * correlation works on mlx4-class hardware, whose native-IB GIDs carry no `ndev_ifindex`.
 */
std::filesystem::path sysfs_device_pci_path(const std::filesystem::path &sysfs_device_link) {
  std::error_code error;
  auto canonical = std::filesystem::canonical(sysfs_device_link, error);
  if (error) {
    return {};
  }
  return canonical;
}

[[nodiscard]] bool is_zero_gid(const ibv_gid &gid) {
  return gid.global.subnet_prefix == 0 && gid.global.interface_id == 0;
}

// An IPv4-mapped GID is ::ffff:a.b.c.d (RFC 4291): ten zero bytes, two 0xff bytes, then the IPv4 address. RoCEv2
// carries the routable IPv4 source and destination in this form.
constexpr std::size_t IPV4_MAPPED_ZERO_BYTES = 10;
constexpr std::size_t IPV4_MAPPED_MARKER_OFFSET = 10;
constexpr std::uint8_t IPV4_MAPPED_MARKER = 0xff;
constexpr std::size_t IPV4_MAPPED_ADDRESS_OFFSET = 12;

[[nodiscard]] bool gid_is_ipv4_mapped(const ibv_gid &gid) {
  for (std::size_t byte = 0; byte < IPV4_MAPPED_ZERO_BYTES; ++byte) {
    if (gid.raw[byte] != 0) {
      return false;
    }
  }
  return gid.raw[IPV4_MAPPED_MARKER_OFFSET] == IPV4_MAPPED_MARKER
      && gid.raw[IPV4_MAPPED_MARKER_OFFSET + 1] == IPV4_MAPPED_MARKER;
}

/** The IPv4 address an IPv4-mapped GID carries, in network byte order. */
[[nodiscard]] std::uint32_t gid_ipv4_network_order(const ibv_gid &gid) {
  std::uint32_t address = 0;
  std::memcpy(&address, &gid.raw[IPV4_MAPPED_ADDRESS_OFFSET], sizeof(address));
  return address;
}

/** A GID of a port that names this interface, with what the choice among several reads. */
struct GidCandidate {
  int table_index;      ///< its index in the hardware GID table, which becomes `ah_attr.grh.sgid_index`
  ibv_gid_type type;    ///< InfiniBand, RoCEv1 or RoCEv2
  net::GidAddress gid;  ///< the 16 raw bytes
  bool matches_ip;      ///< an IPv4-mapped GID whose address is the cluster IP
};

/** One port of one device with everything the rule and the record read about it. */
struct PortCandidate {
  std::string device;
  bool atomic;
  nic::PortFacts facts;
  net::RdmaPort port;
};

// A RoCE GID's rank: RoCEv2 carrying the cluster IP first, then any RoCEv2, then RoCEv1 with the IP, then RoCEv1.
constexpr int RANK_ROCE_V2_CLUSTER_IP = 4;
constexpr int RANK_ROCE_V2 = 3;
constexpr int RANK_ROCE_V1_CLUSTER_IP = 2;
constexpr int RANK_ROCE_V1 = 1;
constexpr int RANK_OTHER = 0;

/** A candidate's rank on a RoCE port (\see select_default_gid). */
[[nodiscard]] int roce_rank(const GidCandidate &candidate) {
  if (candidate.type == IBV_GID_TYPE_ROCE_V2) {
    return candidate.matches_ip ? RANK_ROCE_V2_CLUSTER_IP : RANK_ROCE_V2;
  }
  if (candidate.type == IBV_GID_TYPE_ROCE_V1) {
    return candidate.matches_ip ? RANK_ROCE_V1_CLUSTER_IP : RANK_ROCE_V1;
  }
  return RANK_OTHER;
}

/**
 * The index, in `candidates`, of the GID to use as the port's default. `candidates` is not empty.
 * On InfiniBand it is the first one, the non-zero GID at the lowest table index. On RoCE it is the first one of the
 * highest rank (\see roce_rank). A RoCEv2 GID that carries the cluster IP makes RoCE packets leave with the routable
 * cluster IP as their source. RoCEv1 is L2-only and RoCEv2 is IP-routable, so RoCEv2 is the only choice that works
 * once a router sits between peers. On a flat L2 segment either works.
 */
[[nodiscard]] std::size_t select_default_gid(const std::vector<GidCandidate> &candidates, int link_layer) {
  if (link_layer == IBV_LINK_LAYER_INFINIBAND) {
    return 0;  // the candidates are in table order
  }

  std::size_t best = 0;
  int best_rank = roce_rank(candidates[0]);
  for (std::size_t index = 1; index < candidates.size(); ++index) {
    if (const int rank = roce_rank(candidates[index]); rank > best_rank) {
      best_rank = rank;
      best = index;
    }
  }
  return best;
}

/**
 * The GIDs of port `port` of `device` that name the interface with index `ifindex`. On RoCE they are the GIDs the
 * kernel attributes to the netdev (`ndev_ifindex`). Native InfiniBand GIDs carry no netdev. There every non-zero GID
 * counts when the device sits on the netdev's PCI function (`pci_match`): mlx4 lists 128 entries of which only
 * `gid[0]` is set. `gid_names_netdev` tells whether a GID the kernel attributes to the netdev is among them.
 * `cluster_ip_net` (network order, 0 for none) marks the candidate that carries the cluster IP.
 */
[[nodiscard]] std::vector<GidCandidate> gid_candidates(ibv_context *device, int port, const ibv_port_attr &port_attr,
                                                       int ifindex, bool pci_match, std::uint32_t cluster_ip_net,
                                                       bool &gid_names_netdev) {
  std::vector<GidCandidate> candidates;
  gid_names_netdev = false;
  for (int table_index = 0; table_index < port_attr.gid_tbl_len; table_index++) {
    struct ibv_gid_entry entry{};
    if (ibv_query_gid_ex(device, port, table_index, &entry, 0) != 0) {
      continue;
    }
    const bool netdev_match = std::cmp_equal(entry.ndev_ifindex, ifindex);
    const bool ib_pci_match = port_attr.link_layer == IBV_LINK_LAYER_INFINIBAND && pci_match && !is_zero_gid(entry.gid);
    if (netdev_match || ib_pci_match) {
      gid_names_netdev = gid_names_netdev || netdev_match;
      const bool matches_ip =
          cluster_ip_net != 0U && gid_is_ipv4_mapped(entry.gid) && gid_ipv4_network_order(entry.gid) == cluster_ip_net;
      candidates.push_back(GidCandidate{table_index, static_cast<ibv_gid_type>(entry.gid_type),
                                        net::GidAddress(entry.gid.raw), matches_ip});
    }
  }
  return candidates;
}

/**
 * Appends to `ports` every port of `device` that could be this netdev's: its facts for the rule, its default GID,
 * and the device's name and atomic capability. `netdev_pci` is the netdev's PCI path (empty when unknown).
 */
void describe_device_ports(ibv_device *device, const std::filesystem::path &netdev_pci, int ifindex,
                           std::uint32_t cluster_ip_net, std::vector<PortCandidate> &ports) {
  const std::unique_ptr<struct ibv_context, decltype(&ibv_close_device)> context(ibv_open_device(device),
                                                                                 ibv_close_device);
  if (!context) {
    return;
  }

  struct ibv_device_attr device_attr{};
  if (ibv_query_device(context.get(), &device_attr) != 0) {
    return;
  }

  const auto ibdev_pci =
      sysfs_device_pci_path(std::filesystem::path("/sys/class/infiniband") / ibv_get_device_name(device) / "device");
  const bool pci_match = !netdev_pci.empty() && netdev_pci == ibdev_pci;

  // Whether this device can serve one-sided atomics (CAS/FAA). IBV_ATOMIC_HCA guarantees atomicity against other
  // operations on the same HCA, IBV_ATOMIC_GLOB also against host CPU accesses. Either is enough for RDMA-only
  // CAS, so anything but IBV_ATOMIC_NONE counts.
  const bool atomic = device_attr.atomic_cap != IBV_ATOMIC_NONE;

  for (int port = 1; std::cmp_less_equal(port, device_attr.phys_port_cnt); port++) {
    struct ibv_port_attr port_attr{};
    if (ibv_query_port(context.get(), port, &port_attr) != 0) {
      continue;
    }

    bool gid_names_netdev = false;
    const std::vector<GidCandidate> candidates =
        gid_candidates(context.get(), port, port_attr, ifindex, pci_match, cluster_ip_net, gid_names_netdev);
    if (candidates.empty()) {
      continue;
    }

    // The source GID (RoCEv2 preferred for RoCE, link-local for IB): the one the port advertises (`RdmaPort::gid`,
    // its wire form), whose HW table index becomes ah_attr.grh.sgid_index.
    const GidCandidate &chosen = candidates[select_default_gid(candidates, port_attr.link_layer)];
    const nic::PortFacts facts{.port = port,
                               .active = port_attr.state == IBV_PORT_ACTIVE,
                               .ethernet = port_attr.link_layer == IBV_LINK_LAYER_ETHERNET,
                               .gid_names_netdev = gid_names_netdev,
                               .pci_colocated = pci_match};
    ports.push_back(PortCandidate{
        .device = ibv_get_device_name(device),
        .atomic = atomic,
        .facts = facts,
        .port = net::RdmaPort(port, chosen.gid, port_attr.lid, static_cast<std::uint8_t>(chosen.table_index))});
  }
}

/**
 * The socket the ethtool and the interface ioctls go through. A request names its interface itself, so any socket
 * of the network stack serves. A call opens one, issues its ioctls and closes it.
 * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses the socket.
 */
[[nodiscard]] net::Socket control_socket() {
  return net::Socket(AF_INET, SOCK_DGRAM, 0);
}

/**
 * Issues the ethtool ioctl `request` on the interface `name`.
 * \return 0, or the `errno` of a refused ioctl, read before another call can overwrite it.
 */
[[nodiscard]] int ethtool_ioctl(const net::Socket &socket, const std::string &name, void *request) {
  struct ifreq interface_request{};
  strncpy(interface_request.ifr_name, name.c_str(), IFNAMSIZ - 1);
  interface_request.ifr_data = static_cast<char *>(request);
  return ioctl(socket.fd(), SIOCETHTOOL, &interface_request) == -1 ? errno : 0;
}

// ETHTOOL_GFEATURES fills at most `size` blocks of 32 feature bits each. Room is kept for 1024 bits and the readback
// is clamped to it. The kernel fills two blocks: its feature mask (`netdev_features_t`) has 64 bits.
constexpr std::uint32_t MAX_FEATURE_BLOCKS = 32;

// ETHTOOL_GSSET_INFO answers with one 32-bit count for each string set its mask names. One set is asked for.
constexpr std::size_t STRING_SETS_ASKED = 1;

/** Frees the memory of a `FlexibleRequest`. */
struct RequestFree {
  void operator()(void *request) const noexcept { std::free(request); }
};

/**
 * An ethtool request whose struct ends in a flexible array (`data[]`, `features[]`), with the room of the array
 * behind it. The kernel reads and writes the elements past the struct, so a bare struct would be overrun.
 */
template<typename Request>
using FlexibleRequest = std::unique_ptr<Request, RequestFree>;

/**
 * A zeroed `Request` with room for `elements` array elements of `element_bytes` bytes each, for an ioctl on
 * `interface`.
 * \throws `EnvironmentError` (`allocation`) when the memory cannot be allocated.
 */
template<typename Request>
[[nodiscard]] FlexibleRequest<Request> flexible_request(const std::string &interface, std::size_t elements,
                                                        std::size_t element_bytes) {
  const std::size_t bytes = sizeof(Request) + (elements * element_bytes);
  FlexibleRequest<Request> request(static_cast<Request *>(std::calloc(1, bytes)));
  if (request == nullptr) {
    const int error = errno;
    throw EnvironmentError(
        ErrorCode::ALLOCATION,
        fmt::format("{}: cannot allocate an ethtool request of {} bytes: {}", interface, bytes, std::strerror(error)));
  }
  return request;
}
}  // namespace

NetworkInterface::NetworkInterface(int ifindex) : m_ifindex(ifindex) {
  assert_valid_ifindex();

  // The addresses come first: the RDMA step prefers the GID that carries the default IP.
  discover_addresses();
  discover_rdma_ports();
  discover_features();
}

namespace {
/**
 * The index of the interface named `ifname`.
 * \throws `EnvironmentError` (`no-interface`) when the host has none. The caller wrote a name, so the message gives
 *         it back.
 */
int index_of(const std::string &ifname) {
  const unsigned index = if_nametoindex(ifname.c_str());
  if (index == 0) {
    // The one failure of this lookup is a name the host lacks, so the message says that and not the lookup's errno.
    throw EnvironmentError(ErrorCode::NO_INTERFACE, fmt::format("no interface is named {}", ifname));
  }
  return static_cast<int>(index);
}
}  // namespace

NetworkInterface::NetworkInterface(const std::string &ifname) : NetworkInterface(index_of(ifname)) {}

void NetworkInterface::discover_addresses() {
  const std::string ifname = name();

  struct ifaddrs *first = nullptr;
  if (getifaddrs(&first) == -1) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::NO_INTERFACE,
                           fmt::format("{}: cannot list the addresses of the host: {}", ifname, std::strerror(error)));
  }
  // Owned, so that the list is freed on every way out, a throw below included.
  const std::unique_ptr<struct ifaddrs, decltype(&freeifaddrs)> addresses(first, freeifaddrs);

  for (const struct ifaddrs *entry = addresses.get(); entry != nullptr; entry = entry->ifa_next) {
    if (entry->ifa_addr == nullptr || entry->ifa_name == nullptr || entry->ifa_name != ifname) {
      continue;
    }

    if (entry->ifa_addr->sa_family == AF_INET) {
      const auto *ipv4 = reinterpret_cast<struct sockaddr_in *>(entry->ifa_addr);
      add_ip(net::IpAddress::from_network_u32(ipv4->sin_addr.s_addr));
    } else if (entry->ifa_addr->sa_family == AF_PACKET) {
      const auto *link_layer = reinterpret_cast<struct sockaddr_ll *>(entry->ifa_addr);
      if (link_layer->sll_halen == net::MacAddress::size) {
        set_mac(net::MacAddress(link_layer->sll_addr));
      }
    }
  }
}

void NetworkInterface::require_local(std::string_view action) const {
  if (!m_local) {
    throw LogicError(ErrorCode::REMOTE_INTERFACE, fmt::format("Cannot {} remote interface", action));
  }
}

void NetworkInterface::set_xdp_support(system::XdpSupport support) {
  require_local("set XDP support of");

  m_xdp_support = support;
  m_xdp_probed = true;
}

void NetworkInterface::set_mac(const net::MacAddress &address) {
  require_local("set MAC address of");

  m_mac = address;
}

void NetworkInterface::add_ip(const net::IpAddress &address) {
  require_local("add IP address to");

  m_ips.push_back(address);
}

void NetworkInterface::add_rdma_port(const net::RdmaPort &port) {
  m_rdma_ports.push_back(port);
}

NetworkInterface NetworkInterface::remote(const net::MacAddress &mac, const net::IpAddress &address,
                                          system::XdpSupport xdp_support) {
  NetworkInterface interface;
  interface.set_mac(mac);
  interface.add_ip(address);
  interface.set_xdp_support(xdp_support);
  interface.m_local = false;
  return interface;
}

std::string NetworkInterface::name() const {
  if (!m_local) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE, "Cannot get name of remote interface");
  }

  char name_buffer[IF_NAMESIZE];
  if (if_indextoname(m_ifindex, name_buffer) == nullptr) {
    const int error = errno;
    throw EnvironmentError(
        ErrorCode::NO_INTERFACE,
        fmt::format("interface index {}: cannot find the interface's name: {}", m_ifindex, std::strerror(error)));
  }
  return name_buffer;
}

void NetworkInterface::assert_valid_ifindex() const {
  if (ifindex() <= 0) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE,
                           fmt::format("interface index {}: an index is a positive number", ifindex()));
  }

  (void) name();  // the lookup itself: it throws when the host has no interface at the index
}

void NetworkInterface::discover_rdma_ports() {
  const std::unique_ptr<struct ibv_device *, decltype(&ibv_free_device_list)> devices(ibv_get_device_list(nullptr),
                                                                                      ibv_free_device_list);
  if (!devices) {
    return;
  }

  // The netdev's PCI device path, resolved once: the fallback correlation for native-IB ports, whose GIDs carry
  // no `ndev_ifindex` on mlx4-class hardware such as a ConnectX-3 VPI card.
  const auto netdev_pci = sysfs_device_pci_path("/sys/class/net/" + name() + "/device");

  // The cluster IP, in network byte order. The RoCEv2 GID that carries it is preferred, so RoCE traffic is sourced
  // from the routable cluster IP.
  const std::uint32_t cluster_ip_net = m_ips.empty() ? 0U : m_ips[m_default_ip_index].get_network_u32();

  // Every port of every device that could be this netdev's, with the facts the rule reads. The rule then keeps one.
  std::vector<PortCandidate> ports;
  for (struct ibv_device *const *device = devices.get(); *device != nullptr; ++device) {
    describe_device_ports(*device, netdev_pci, m_ifindex, cluster_ip_net, ports);
  }

  std::vector<nic::PortFacts> facts;
  facts.reserve(ports.size());
  for (const PortCandidate &candidate : ports) {
    facts.push_back(candidate.facts);
  }

  // The port follows the netdev. It is the one whose GID table names this interface, or the one on its PCI function
  // for an InfiniBand port under an IPoIB interface. On a VPI card with one port per link layer, the Ethernet netdev
  // gets the RoCE port and the IPoIB netdev gets the InfiniBand port.
  const std::optional<nic::ChosenPort> choice = nic::choose_rdma_port(facts);
  if (!choice.has_value()) {
    return;
  }

  // Every device-level fact (the name, the atomics, the Ethernet flags) describes the chosen port's device.
  for (const PortCandidate &candidate : ports) {
    if (candidate.facts.port != choice->port) {
      continue;
    }
    m_rdma_name = candidate.device;
    m_rdma_atomic = candidate.atomic;

    // Whether the port the cluster interface maps to is an active Ethernet (RoCE) port of a hardware device: what a
    // hardware multicast group needs. The record carries it in the RDMA blob, and the group is a cluster-wide
    // decision over every node's flag. A software device (soft-RoCE, soft-iWARP) has no such group. Its flag is
    // false, so the cluster takes the fan-out everywhere.
    m_ethernet_active =
        candidate.facts.ethernet && candidate.facts.active && !nic::is_software_rdma_device(candidate.device);
    m_rdma_ethernet = candidate.facts.ethernet;  // the link layer itself: what a record line names as the fabric

    add_rdma_port(candidate.port);
    Logger::get().info("RDMA port {} of {} ({}, {}) chosen for {} by the rule: {}", candidate.facts.port,
                       candidate.device, candidate.facts.ethernet ? "Ethernet" : "InfiniBand",
                       candidate.facts.active ? "active" : "not active", name(), choice->rule);
    break;
  }
}

void NetworkInterface::discover_features() {
  const net::Socket socket = control_socket();
  const std::string ifname = name();

  // How many features the driver names: the size of one string set, with room for that one count.
  auto string_set_sizes = flexible_request<ethtool_sset_info>(ifname, STRING_SETS_ASKED, sizeof(std::uint32_t));
  string_set_sizes->cmd = ETHTOOL_GSSET_INFO;
  string_set_sizes->reserved = 0;
  // The mask has one bit for each string set. This one asks for the count of the features set alone.
  string_set_sizes->sset_mask = 1ULL << ETH_SS_FEATURES;
  if (const int error = ethtool_ioctl(socket, ifname, string_set_sizes.get()); error != 0) {
    throw EnvironmentError(
        ErrorCode::INTERFACE_QUERY,
        fmt::format("{}: cannot read the count of ethtool feature strings: {}", ifname, std::strerror(error)));
  }

  // The kernel clears the mask for a set the driver lacks: no feature then.
  const std::uint32_t feature_count = string_set_sizes->sset_mask != 0 ? string_set_sizes->data[0] : 0;

  // Their names: one string of ETH_GSTRING_LEN bytes for each feature.
  auto strings = flexible_request<ethtool_gstrings>(ifname, feature_count, ETH_GSTRING_LEN);
  strings->cmd = ETHTOOL_GSTRINGS;
  strings->string_set = ETH_SS_FEATURES;
  strings->len = feature_count;
  if (const int error = ethtool_ioctl(socket, ifname, strings.get()); error != 0) {
    throw EnvironmentError(
        ErrorCode::INTERFACE_QUERY,
        fmt::format("{}: cannot read the ethtool feature strings: {}", ifname, std::strerror(error)));
  }

  for (std::size_t index = 0; index < feature_count; ++index) {
    strings->data[((index + 1) * ETH_GSTRING_LEN) - 1] = '\0';  // every name terminated, whatever the driver wrote
  }

  // Their state: one block of `active` and `available` bits for every 32 features.
  auto features = flexible_request<ethtool_gfeatures>(ifname, MAX_FEATURE_BLOCKS, sizeof(ethtool_get_features_block));
  features->cmd = ETHTOOL_GFEATURES;
  features->size = MAX_FEATURE_BLOCKS;
  if (const int error = ethtool_ioctl(socket, ifname, features.get()); error != 0) {
    throw EnvironmentError(ErrorCode::INTERFACE_QUERY,
                           fmt::format("{}: cannot read the ethtool feature bitmap: {}", ifname, std::strerror(error)));
  }

  for (std::size_t index = 0; index < feature_count; ++index) {
    if (strings->data[index * ETH_GSTRING_LEN] == '\0') {
      continue;  // an unnamed bit
    }

    // A feature's index is its bit in the bitmap: block index / 32, mask 1 << (index % 32) (\see nic::Feature::bit).
    const std::uint32_t block = index / nic::BITS_PER_FEATURE_BLOCK;
    const std::uint32_t mask = 1U << (index % nic::BITS_PER_FEATURE_BLOCK);
    if (block >= MAX_FEATURE_BLOCKS) {
      break;  // more feature bits than the room kept: the tail is ignored
    }

    const bool active = (features->features[block].active & mask) != 0;
    const bool available = (features->features[block].available & mask) != 0;
    m_features.emplace(reinterpret_cast<char *>(strings->data + (index * ETH_GSTRING_LEN)),
                       nic::Feature(active, available, static_cast<int>(index)));
  }
}

std::optional<unsigned> NetworkInterface::add_ntuple(FlowType flow_type, union ethtool_flow_union value,
                                                     union ethtool_flow_union mask, int action) {
  require_local("add ntuple to");

  auto ntuple_feature = feature(nic::Feature::Type::NTUPLE_FILTERS);
  if (!ntuple_feature || !ntuple_feature->available()) {
    return std::nullopt;  // the NIC has no ntuple filters
  }
  if (!ntuple_feature->active()) {
    set_feature(nic::Feature::Type::NTUPLE_FILTERS, true);
  }

  // The rule, as `ethtool -N <ifname> flow-type <type> ... action <queue> loc 0` writes it.
  const net::Socket socket = control_socket();
  struct ethtool_rx_flow_spec rule{};
  rule.flow_type = static_cast<std::uint32_t>(flow_type);
  rule.h_u = value;
  rule.m_u = mask;
  rule.ring_cookie = action;
  rule.location = 0;

  struct ethtool_rxnfc request{};
  request.cmd = ETHTOOL_SRXCLSRLINS;
  request.fs = rule;
  if (const int error = ethtool_ioctl(socket, name(), &request); error != 0) {
    throw EnvironmentError(ErrorCode::INTERFACE_QUERY,
                           fmt::format("{}: cannot add the ntuple rule: {}", name(), std::strerror(error)));
  }
  return request.fs.location;  // where the driver placed it
}

void NetworkInterface::remove_ntuple(unsigned location) const {
  require_local("remove an ntuple rule from a");

  const net::Socket socket = control_socket();
  struct ethtool_rxnfc request{};
  request.cmd = ETHTOOL_SRXCLSRLDEL;
  request.fs.location = location;
  if (const int error = ethtool_ioctl(socket, name(), &request); error != 0) {
    throw EnvironmentError(
        ErrorCode::INTERFACE_QUERY,
        fmt::format("{}: cannot remove the ntuple rule at {}: {}", name(), location, std::strerror(error)));
  }
}

std::optional<unsigned> NetworkInterface::ntuple_rule_action(unsigned location) const {
  require_local("read an ntuple rule of a");

  const net::Socket socket = control_socket();
  struct ethtool_rxnfc request{};
  request.cmd = ETHTOOL_GRXCLSRULE;
  request.fs.location = location;
  if (ethtool_ioctl(socket, name(), &request) != 0 || request.fs.ring_cookie == RX_CLS_FLOW_DISC) {
    return std::nullopt;
  }
  return static_cast<unsigned>(request.fs.ring_cookie);
}

std::optional<unsigned> NetworkInterface::ntuple_rule_count() const {
  require_local("count the ntuple rules of a");

  auto ntuple_feature = feature(nic::Feature::Type::NTUPLE_FILTERS);
  if (!ntuple_feature || !ntuple_feature->available()) {
    return std::nullopt;
  }

  const net::Socket socket = control_socket();
  struct ethtool_rxnfc request{};
  request.cmd = ETHTOOL_GRXCLSRLCNT;
  if (const int error = ethtool_ioctl(socket, name(), &request); error != 0) {
    throw EnvironmentError(ErrorCode::INTERFACE_QUERY,
                           fmt::format("{}: cannot count the ntuple rules: {}", name(), std::strerror(error)));
  }
  return request.rule_cnt;
}

unsigned NetworkInterface::mtu() const {
  require_local("get MTU of");

  struct ifreq request{};
  strncpy(request.ifr_name, name().c_str(), IFNAMSIZ - 1);
  const net::Socket socket = control_socket();
  if (ioctl(socket.fd(), SIOCGIFMTU, &request) == -1) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::INTERFACE_QUERY,
                           fmt::format("{}: cannot read the MTU: {}", name(), std::strerror(error)));
  }
  return static_cast<unsigned>(request.ifr_mtu);
}

std::string NetworkInterface::driver() const {
  require_local("get driver of");

  const net::Socket socket = control_socket();
  struct ethtool_drvinfo driver_info{};
  driver_info.cmd = ETHTOOL_GDRVINFO;
  if (ethtool_ioctl(socket, name(), &driver_info) != 0) {
    return "";  // no driver info (the loopback): not an error, nothing to key a driver rule on
  }
  return {driver_info.driver, strnlen(driver_info.driver, sizeof(driver_info.driver))};
}

unsigned NetworkInterface::rx_queue_count() const {
  require_local("query the queues of a");

  const net::Socket socket = control_socket();
  struct ethtool_channels channels{};
  channels.cmd = ETHTOOL_GCHANNELS;
  if (ethtool_ioctl(socket, name(), &channels) != 0) {
    return 1;  // no channel information (veth, loopback, a driver without set_channels): one queue
  }

  if (channels.combined_count > 0) {
    return channels.combined_count;
  }
  if (channels.rx_count > 0) {
    return channels.rx_count;
  }
  return 1;
}

void NetworkInterface::set_feature(const nic::Feature::Type type, bool active) {
  require_local("set feature of");

  const std::string type_name(type.to_string());
  if (!m_features.at(type_name).available()) {
    throw EnvironmentError(
        ErrorCode::INTERFACE_QUERY,
        fmt::format("{}: the ethtool feature {} is not available on this interface, so it cannot be set", name(),
                    type_name));
  }
  const net::Socket socket = control_socket();

  // ETHTOOL_SFEATURES takes `size` blocks, and the block of the feature must be among them. So every block up to it
  // is sent, the others with an empty `valid` mask, which leaves them untouched.
  const nic::Feature::Bit bit = m_features.at(type_name).bit();
  const std::size_t blocks = static_cast<std::size_t>(bit.block) + 1;
  const std::string ifname = name();
  auto request = flexible_request<ethtool_sfeatures>(ifname, blocks, sizeof(ethtool_set_features_block));
  request->cmd = ETHTOOL_SFEATURES;
  request->size = static_cast<std::uint32_t>(blocks);
  request->features[bit.block].valid = bit.mask;
  request->features[bit.block].requested = active ? bit.mask : 0;
  if (const int error = ethtool_ioctl(socket, ifname, request.get()); error != 0) {
    throw EnvironmentError(
        ErrorCode::INTERFACE_QUERY,
        fmt::format("{}: cannot set the ethtool feature {}: {}", ifname, type_name, std::strerror(error)));
  }

  m_features.at(type_name).set_active(active);
}

}  // namespace commpass::system
