#include "backends/rdma/multicast.h"

#include "backends/rdma/ibutils.h"
#include "net/wire.h"
#include "utils/error.h"
#include "utils/fnv.h"
#include "utils/logger.h"
#include "utils/types.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

/*
 * The paths of the multicast channel (layer 7, backends/rdma): the source GID the group's address handle sends from,
 * the cluster's group address derived from its peer list. Then the construction (the pair, the join, the handle), one
 * post to the group, one receive slot posted. The header carries the contract.
 */

namespace commpass::backends::rdma {

namespace {
/** The first byte of an IPv6 link-local address (fe80::/10) and, in the second byte, the two top bits that complete the
 * prefix. */
constexpr std::uint8_t LINK_LOCAL_FIRST_BYTE = 0xfe;
constexpr std::uint8_t LINK_LOCAL_SECOND_BYTE_MASK = 0xc0;  // the top two bits of the second byte
constexpr std::uint8_t LINK_LOCAL_SECOND_BYTE_BITS = 0x80;  // are 10: fe80 to febf

/** A GID table is at most this long: a bound on a driver's claim when the table is scanned. */
constexpr int GID_TABLE_SCAN_LIMIT = 256;

/** Whether the GID is link-local (fe80::/10): the first byte is fe and the top two bits of the second are 10. */
bool is_link_local(const union ibv_gid &gid) {
  return gid.raw[0] == LINK_LOCAL_FIRST_BYTE
      && (gid.raw[1] & LINK_LOCAL_SECOND_BYTE_MASK) == LINK_LOCAL_SECOND_BYTE_BITS;
}

/**
 * The source GID index of the group's address handle. It is the port's first link-local RoCE v2 entry, else its first
 * RoCE v2 entry, else 0 (RoCE v1, the only entry mlx4 populates). The index picks the framing of the frames sent, and
 * RoCE v2 is what a snooping switch forwards (\see MulticastChannel). The source GID names no sender: the frame header
 * does.
 */
std::uint8_t multicast_sgid_index(struct ibv_context *context, std::uint8_t port) {
  struct ibv_port_attr port_attr{};
  if (ibv_query_port(context, port, &port_attr) != 0) {
    return 0;
  }
  int first_v2 = -1;
  for (int j = 0; j < port_attr.gid_tbl_len && j < GID_TABLE_SCAN_LIMIT; j++) {
    struct ibv_gid_entry entry{};
    if (ibv_query_gid_ex(context, port, static_cast<std::uint32_t>(j), &entry, 0) != 0) {
      continue;
    }
    if (entry.gid_type != IBV_GID_TYPE_ROCE_V2) {
      continue;
    }
    if (is_link_local(entry.gid)) {
      return static_cast<std::uint8_t>(j);
    }
    if (first_v2 < 0) {
      first_v2 = j;
    }
  }
  return first_v2 < 0 ? 0 : static_cast<std::uint8_t>(first_v2);
}

// The first twelve bytes of every commpass group GID: a link-local-scope multicast address (ff12::/16) with a prefix
// of the library's own. The last four are the cluster's (\see MulticastChannel::group_gid).
constexpr std::array<std::uint8_t, 12> MULTICAST_GID_PREFIX = {0xff, 0x12, 0x60, 0x1b, 'c', 'o',
                                                               'm',  'm',  'p',  'a',  's', 's'};

/** Where the cluster's four bytes go: right after the prefix, the GID's last four bytes (12 to 15). */
constexpr std::size_t GROUP_ID_OFFSET = MULTICAST_GID_PREFIX.size();

/** The permissive LID (all ones): the destination any port accepts and a switch forwards; ignored on RoCE, where the
 * GID is the address. */
constexpr std::uint16_t PERMISSIVE_LID = 0xFFFF;

/**
 * Refuses a cluster port that is not an active Ethernet (RoCE) port: there `ibv_attach_mcast` joins a group without a
 * subnet manager. The channel never picks another port of the device in the port's place.
 * \throws `EnvironmentError` (`verbs-setup`) when the port cannot be queried; `ConfigError` (`plane-unsupported`) when
 * it is down or runs InfiniBand.
 */
void require_ethernet_port(struct ibv_context *context, std::uint8_t port) {
  struct ibv_port_attr attr{};
  if (ibv_query_port(context, port, &attr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, fmt::format("Multicast: cannot query port {}", port));
  }
  if (attr.state != IBV_PORT_ACTIVE || attr.link_layer != IBV_LINK_LAYER_ETHERNET) {
    throw ConfigError(
        ErrorCode::PLANE_UNSUPPORTED,
        fmt::format(
            "Multicast needs the cluster interface's port to be an active Ethernet (RoCE) port; port {} is {}{}: native-IB groups (SA join) are not implemented",
            port, attr.link_layer == IBV_LINK_LAYER_ETHERNET ? "Ethernet" : "InfiniBand",
            attr.state == IBV_PORT_ACTIVE ? "" : " and not active"));
  }
}
}  // namespace

/**
 * FNV-1a (32 bits) over every endpoint in position order: the four bytes of the IPv4 address, then the two of the
 * port, most significant first. The four bytes of the hash are written big-endian after the prefix.
 */
union ibv_gid MulticastChannel::group_gid(std::span<const system::Endpoint> endpoints) noexcept {
  std::uint32_t hash = utils::FNV1A_32_OFFSET_BASIS;
  const auto mix_big_endian = [&hash](std::uint64_t value, std::size_t bytes) {
    for (std::size_t i = bytes; i > 0; --i) {  // the most significant byte first
      hash = utils::fnv1a_32(hash, static_cast<std::uint8_t>(value >> ((i - 1) * utils::BITS_PER_BYTE)));
    }
  };
  for (const system::Endpoint &endpoint : endpoints) {
    mix_big_endian(endpoint.ip.get_host_u32(), sizeof(std::uint32_t));
    mix_big_endian(endpoint.port, sizeof(std::uint16_t));
  }
  union ibv_gid gid{};
  std::ranges::copy(MULTICAST_GID_PREFIX, gid.raw);
  net::wire::put_u32(gid.raw, GROUP_ID_OFFSET, hash);  // the hash's bytes, most significant first
  return gid;
}

/**
 * The port checked to be an active Ethernet one, the pair taken to RTS. The group computed from the peer list and
 * joined (the receive side), the address handle to it built with the RoCE v2 source GID (the send side). Last, the
 * MLD membership held.
 */
MulticastChannel::MulticastChannel(struct ibv_context *context, struct ibv_pd *pd, std::uint32_t lkey,
                                   CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                   const system::Cluster &cluster, mem::BufferedArena &arena, std::uint8_t port)
    : m_arena(arena), m_lkey(lkey), m_max_payload(ud_payload_limit(active_mtu(context, port))),
      m_receive_slots(receive_slots_of(arena.geometry())), m_send_wr(send_wr_of(arena.geometry())),
      m_qp(
          UDQueuePair::create(pd, send_cq, receive_cq, static_cast<int>(m_send_wr), static_cast<int>(m_receive_slots))),
      m_ah(nullptr, ibv_destroy_ah) {
  require_ethernet_port(context, port);
  m_qp.init(port).rtr().rts();

  // This cluster's group: every node computes it from the peer list in position order, and another cluster's frames
  // go to another group.
  std::vector<system::Endpoint> endpoints;
  endpoints.reserve(cluster.size());
  for (std::size_t position = 0; position < cluster.size(); ++position) {
    endpoints.push_back(cluster.peer_entry(net::Position{static_cast<std::uint16_t>(position)}).endpoint);
  }
  m_group_gid = group_gid(endpoints);

  // The join, the receive side: it programs the HCA to accept the group's frames and deliver them to this pair. The
  // mlid is 0, since RoCE has no subnet-manager LID.
  if (ibv_attach_mcast(m_qp.get(), &m_group_gid, 0) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to attach the multicast group");
  }

  // The group's address handle, the send side: one post to it reaches every attached pair, and the fabric replicates.
  // The source GID index picks the RoCE framing a snooping switch forwards (\see multicast_sgid_index).
  struct ibv_ah_attr ah_attr{};
  ah_attr.is_global = 1;
  std::memcpy(ah_attr.grh.dgid.raw, m_group_gid.raw, sizeof(m_group_gid.raw));
  ah_attr.grh.flow_label = 0;
  ah_attr.grh.sgid_index = multicast_sgid_index(context, port);
  ah_attr.grh.hop_limit = 1;  // stay on the local subnet
  ah_attr.dlid = PERMISSIVE_LID;
  ah_attr.sl = 0;
  ah_attr.src_path_bits = 0;
  ah_attr.port_num = port;
  m_ah.reset(ibv_create_ah(pd, &ah_attr));
  if (!m_ah) {
    ibv_detach_mcast(m_qp.get(), &m_group_gid, 0);
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create the multicast address handle");
  }

  // The switch's side: the attach programs the HCA, not the fabric. A snooping switch learns a listener from an MLD
  // report, which the kernel sends for a socket joined to the group's address on the interface.
  hold_membership(cluster.local().interface().name());
}

MulticastChannel::~MulticastChannel() {
  if (m_membership >= 0) {
    ::close(m_membership);  // leaves the group: the kernel sends the MLD done report
  }
  // Detach before the QP is destroyed; failure here is not actionable.
  ibv_detach_mcast(m_qp.get(), &m_group_gid, 0);
}

std::string MulticastChannel::group_address(const union ibv_gid &gid) {
  std::array<char, INET6_ADDRSTRLEN> text{};
  struct in6_addr address{};
  std::memcpy(&address, gid.raw, sizeof(address));
  if (::inet_ntop(AF_INET6, &address, text.data(), text.size()) == nullptr) {
    return "?";
  }
  return text.data();
}

void MulticastChannel::hold_membership(std::string_view interface_name) {
  const std::string name(interface_name);
  const unsigned index = ::if_nametoindex(name.c_str());
  const int fd = ::socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  struct ipv6_mreq request{};
  std::memcpy(&request.ipv6mr_multiaddr, m_group_gid.raw, sizeof(request.ipv6mr_multiaddr));
  request.ipv6mr_interface = index;
  if (index == 0 || fd < 0 || ::setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request, sizeof(request)) != 0) {
    Logger::get().warning(
        "RDMA multicast: no MLD membership for the group {} on {} ({}): a switch with multicast snooping may drop the group's frames",
        group_address(m_group_gid), name, std::strerror(errno));
    if (fd >= 0) {
      ::close(fd);
    }
    return;
  }
  m_membership = fd;
  Logger::get().info("RDMA multicast: MLD membership for the group {} held on {}", group_address(m_group_gid), name);
}

std::uint32_t MulticastChannel::qpn() const {
  return m_qp.get()->qp_num;
}

bool MulticastChannel::post_send(const mem::ViewBuffer &buffer, WorkRequestID id) {
  if (buffer.size() > m_max_payload) {
    throw ConfigError(
        ErrorCode::PAYLOAD_TOO_LARGE,
        fmt::format(
            "Multicast frame exceeds the UD MTU: {} bytes (the eight-byte frame header and the payload), limit {}",
            buffer.size(), m_max_payload));
  }
  return m_qp.post_send(reinterpret_cast<std::uintptr_t>(buffer.data()), buffer.size(), m_lkey, id, IBV_SEND_SIGNALED,
                        m_ah.get(), static_cast<int>(MULTICAST_QPN));
}

void MulticastChannel::post_receive_slot(std::size_t slot) {
  ++m_reposts;
  const mem::ViewBuffer buffer = m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(slot);
  m_qp.post_receive(reinterpret_cast<std::uintptr_t>(buffer.data()), buffer.size(), m_lkey,
                    WorkRequestID(WorkRequestID::RECEIVE, static_cast<std::uint16_t>(slot)));
}

}  // namespace commpass::backends::rdma
