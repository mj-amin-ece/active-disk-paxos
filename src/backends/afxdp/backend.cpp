#include "backends/afxdp/backend.h"

#include "backends/afxdp/frame_limit.h"
#include "backends/afxdp/kernel_rule.h"
#include "backends/afxdp/queue_set.h"
#include "backends/payload_limit.h"
#include "backends/port_rule.h"
#include "backends/xdp_offload.h"
#include "net/wire.h"
#include "utils/error.h"
#include "utils/logger.h"
#include "xdp/programs/dispatcher.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>
#include <vector>

/*
 * The AF_XDP backend's paths (layer 7, backends): the addressability rule the registry asks, the redirect program's
 * installation, and the construction with its steering rule and kernel check. Then a packet built in a UMEM frame,
 * the headers formed and the frame sent, the readiness contract, and the registry entry. The header carries the
 * contract.
 */

namespace commpass::backends::afxdp {

namespace {
/**
 * Whether AF_XDP's data plane can address this cluster at all: one process per queue set.
 *
 * An XSK owns the queue it is bound to, so two processes on one host are addressable only with steered, disjoint
 * queue sets. The port is not a limit. The frames carry the port of this process as source and the peer's as
 * destination. The redirect program and the steering rule take the port of this process. The receive path resolves
 * the sender by the tuple the frames carry.
 *
 * Every node evaluates this over the same cluster view, so every node gets the same result and `choose_backend`
 * cannot split the cluster. The registry refuses an explicitly requested AF_XDP the cluster cannot address
 * (`backend-unavailable`). That refusal names the kind alone, so the reason is logged here at WARNING.
 */
[[nodiscard]] bool afxdp_addressable(const system::System &local,
                                     std::span<const system::RemoteSystem> nodes) noexcept {
  // Two records of one host are compatible when both carry a steered queue set and the sets are disjoint. A record
  // without the set counts as unsteered.
  const auto compatible = [](const system::System &one, const system::System &other) {
    const auto &set_one = one.afxdp_queues();
    const auto &set_other = other.afxdp_queues();
    return set_one.has_value() && set_other.has_value() && set_one->second && set_other->second
        && (set_one->first & set_other->first) == 0;
  };

  const auto describe = [](const system::System &node) {
    const auto &set = node.afxdp_queues();
    return !set.has_value() ? std::string("no queue set")
                            : fmt::format("{}queues {:#x}", set->second ? "steered " : "unsteered ", set->first);
  };

  // One host is one default IP: this node against each peer, then each pair of peers.
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i].interface().default_ip() == local.interface().default_ip() && !compatible(local, nodes[i])) {
      Logger::get().warning(
          "AF_XDP: this node and {} share host {} without steered, disjoint queue sets ({}; {}): one process per queue set, so the cluster cannot address AF_XDP",
          nodes[i].name(), local.interface().default_ip().to_string(), describe(local), describe(nodes[i]));
      return false;
    }

    for (std::size_t j = i + 1; j < nodes.size(); ++j) {
      if (nodes[i].interface().default_ip() == nodes[j].interface().default_ip() && !compatible(nodes[i], nodes[j])) {
        Logger::get().warning(
            "AF_XDP: {} and {} share host {} without steered, disjoint queue sets ({}; {}): one process per queue set, so the cluster cannot address AF_XDP",
            nodes[i].name(), nodes[j].name(), nodes[i].interface().default_ip().to_string(), describe(nodes[i]),
            describe(nodes[j]));
        return false;
      }
    }
  }

  return true;
}

/** The AF_XDP capability blob: a flag byte (bit 0: the NIC steers the port to the set's one queue), then the queue
 * mask, big-endian (9 bytes). */
constexpr std::size_t AFXDP_BLOB_SIZE = 1 + sizeof(std::uint64_t);
constexpr std::uint8_t STEERED_FLAG = 1;
}  // namespace

int Backend::insert_afxdp_program(xdp::Dispatcher &dispatcher, std::uint16_t port) {
  dispatcher.emplace_afxdp_program(port);
  return dispatcher.get_afxdp_program(port).redirect_map_fd();
}

/**
 * Builds the backend in eight steps:
 * - the UMEM, and the queue set resolved from the request, both in the member initializers (\see resolve_queue_set);
 * - the slot geometry checked against the UMEM frame and the MTU;
 * - the ntuple rule steering this process's port to the set's one queue, when the NIC steers (\see port_rule);
 * - the redirect program installed;
 * - one socket per queue of the set over the one UMEM, the first driving the UMEM's own rings;
 * - for several sockets, an epoll set over their descriptors as the readiness;
 * - the multicast mode decided from the records, as the UDP backend decides it;
 * - the kernel rule checked and logged (\see afxdp_kernel_warning).
 */
Backend::Backend(system::Cluster &cluster, system::NetworkInterface &interface,
                 const std::function<xdp::Dispatcher &()> &dispatcher, int umem_frames,
                 std::span<const unsigned> queues, const mem::ArenaGeometry &arena)
    : backends::Backend(cluster.self(), cluster.size()), m_cluster(cluster), m_interface(interface),
      m_umem(static_cast<std::uint32_t>(umem_frames)),
      m_queue_set(resolve_queue_set(queues, interface.ntuple_rule_count().has_value(), interface.rx_queue_count())),
      m_mtu(interface.mtu()), m_payload_limit(payload_limit(m_mtu, afxdp::Umem::DEFAULT_FRAME_SIZE)),
      m_limit_where(fmt::format("a frame on {} (MTU {})", interface.name(), m_mtu)), m_port(cluster.local().port()),
      m_multicast{MulticastMode::BROADCAST, {}}, m_dispatcher(dispatcher) {
  // The slot geometry checked: a slot above the UMEM frame or above the MTU throws `ConfigError`. The slot is only a
  // bound here. The payload limit stays what the MTU and the UMEM frame decide, and the frames stay the UMEM's.
  if (arena.slot_bytes > afxdp::Umem::DEFAULT_FRAME_SIZE) {
    throw ConfigError(
        ErrorCode::INVALID_OPTION,
        fmt::format("AF_XDP: a slot of {} bytes exceeds the UMEM frame of {} bytes (Options::arena.slot_bytes)",
                    arena.slot_bytes, afxdp::Umem::DEFAULT_FRAME_SIZE));
  }
  if (arena.slot_bytes > m_mtu) {
    throw ConfigError(
        ErrorCode::SLOT_EXCEEDS_MTU,
        fmt::format(
            "AF_XDP: a slot of {} bytes exceeds the MTU of {} ({} bytes): a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU",
            arena.slot_bytes, interface.name(), m_mtu));
  }

  // One held flag per UMEM frame: the slot a routine holds is the frame's index.
  size_held_slots(static_cast<std::size_t>(umem_frames));

  // The ntuple rule steering this process's port to the set's one queue, when the NIC steers. Its location is
  // remembered for the destructor to remove. A NIC that takes rules but refused this one cannot honour a steered set.
  const std::vector<unsigned> set = m_queue_set.queues();
  if (m_queue_set.steered) {
    const PortRule rule = port_rule(m_port);
    m_steering_location = interface.add_ntuple(system::FlowType::UDP_V4, {.udp_ip4_spec = rule.spec},
                                               {.udp_ip4_spec = rule.mask}, static_cast<int>(set.front()));
    if (!m_steering_location.has_value()) {
      throw ConfigError(
          ErrorCode::QUEUES,
          fmt::format(
              "AF_XDP: {} takes ntuple rules but refused the one steering port {} to queue {}: the set {} cannot be honoured",
              interface.name(), m_port, set.front(), m_queue_set.to_string()));
    }
  }

  // The redirect program installed: each socket enters its queue in the program's XSK map.
  const int map_fd = insert_afxdp_program(dispatcher(), m_port);

  // One socket per queue of the set over the one UMEM. The first drives the UMEM's own rings and sends. Each keeps
  // its share of the receive half posted on its fill ring.
  const auto fill_target = static_cast<std::uint32_t>(static_cast<std::size_t>(umem_frames) / 2 / set.size());
  for (std::size_t i = 0; i < set.size(); ++i) {
    m_sockets.push_back(std::make_unique<afxdp::Socket>(m_cluster, interface, set[i], map_fd, m_umem, m_stats, *this,
                                                        i == 0 ? Socket::Rings::UMEM : Socket::Rings::OWN,
                                                        fill_target));
  }

  // For several sockets, an epoll set over their descriptors as the readiness. One socket's own descriptor serves
  // otherwise.
  if (m_sockets.size() > 1) {
    m_epoll = ::epoll_create1(EPOLL_CLOEXEC);
    if (m_epoll < 0) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("AF_XDP: the readiness set over {} sockets could not be created: {}",
                                         m_sockets.size(), std::strerror(errno)));
    }

    for (const auto &socket : m_sockets) {
      epoll_event event{};
      event.events = EPOLLIN;
      event.data.fd = socket->fd();
      if (::epoll_ctl(m_epoll, EPOLL_CTL_ADD, socket->fd(), &event) != 0) {
        throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                               fmt::format("AF_XDP: the socket of queue {} could not join the readiness set: {}",
                                           socket->queue(), std::strerror(errno)));
      }
    }
  }

  // The queues the sockets bound, logged once.
  if (m_queue_set.steered) {
    Logger::get().info("AF_XDP: the socket on RX queue {} of {}, the port's rule steering to it", set.front(),
                       interface.name());
  } else {
    Logger::get().info("AF_XDP: no flow steering on {}: {} socket(s) on RX queue(s) {}{}", interface.name(),
                       m_sockets.size(), m_queue_set.to_string(),
                       m_sockets.size() > 1 ? ", the interrupts' placement left to the host" : "");
  }

  // The multicast mode decided from the records, as the UDP backend decides it: by the peers' ports. A broadcast
  // frame reaches the peers that bound this process's port and no other. A cluster whose processes bound different
  // ports therefore takes one frame per peer at its own port.
  std::vector<std::pair<net::Position, std::uint16_t>> peer_ports;
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    peer_ports.emplace_back(remote.position(), remote.port());
  }
  m_multicast = decide_multicast_by_port(std::nullopt, m_port, peer_ports);
  Logger::get().info("AF_XDP multicast: {}", m_multicast.reason);

  // The kernel rule checked and logged: a warning on the mlx5 driver under a kernel with its fill-ring bug.
  if (const auto warning = afxdp_kernel_warning(interface.driver(), cluster.local().kernel().version());
      warning.has_value()) {
    Logger::get().warning("{}", *warning);
  }
}

net::Packet<mem::ViewBuffer> Backend::create_packet(net::Position peer, std::size_t payload_bytes) {
  // The headers are formed once, by the send. `send_generic` cannot assume a pre-formed packet, since the broadcast
  // hands it a bare frame. `create_packet` only reserves.
  require_peer(peer);
  return create_packet(payload_bytes);
}

net::Packet<mem::ViewBuffer> Backend::create_packet(std::size_t payload_bytes) {
  check_payload(payload_bytes, m_payload_limit, m_limit_where);
  const auto packet_size = Headers::size + payload_bytes;
  m_sockets.front()->wait_for_free_frame();
  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(m_umem.acquire_buffer(packet_size));
  net::frame_header(packet) = net::FrameHeader{};
  return packet;
}

/** Closes the readiness set, then removes the steering rule. */
Backend::~Backend() {
  if (m_epoll >= 0) {
    ::close(m_epoll);
  }
  // The steering rule leaves with the backend: a rule left behind would steer the next process's frames to a queue
  // nobody reads.
  if (!m_steering_location.has_value()) {
    return;
  }
  try {
    m_interface.remove_ntuple(*m_steering_location);
  } catch (const std::exception &e) {  // nothing to do from a destructor but say so
    Logger::get().warning("AF_XDP: the steering rule at location {} on {} was not removed: {}", *m_steering_location,
                          m_interface.name(), e.what());
  }
}

/**
 * Forms all three transport headers itself. Both `create_packet` overloads only reserve a frame and set its frame
 * header, and a UMEM frame is not zeroed. Without the `reset()` and `set_protocol()` here, a frame would leave with
 * the version, TTL and protocol its bytes held before: transmitted, but rejected by every receiver's UDP classifier.
 * The kernel stack, the XSK redirect program and the kernel-side routines all reject it.
 */
bool Backend::send_generic(const net::MacAddress &remote_mac, const net::IpAddress &remote_ip,
                           std::uint16_t remote_port, net::Packet<mem::ViewBuffer> &packet) {
  if (!packet.buffer().in(m_umem.buffer())) {
    // The ownership rule, checked before a header is written into a buffer that is not ours.
    throw LogicError(
        ErrorCode::FOREIGN_BUFFER,
        "AF_XDP: the packet is not a frame of this backend's UMEM (create the packet with the backend that sends it)");
  }
  if (const std::size_t frame = m_umem.offset_of(packet.buffer().data()) / afxdp::Umem::DEFAULT_FRAME_SIZE;
      is_held(frame)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "AF_XDP: frame {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            frame));
  }

  packet.get_header<net::EthernetHeader, Headers>()
      .reset()
      .set_from(m_interface.mac())
      .set_to(remote_mac)
      .set_type(ETH_P_IP);

  auto &ip_header = packet.get_header<net::IpHeader, Headers>();
  ip_header.reset()
      .set_from(m_interface.default_ip())
      .set_to(remote_ip)
      .set_protocol(IPPROTO_UDP)
      .set_total_length(packet.size() - net::EthernetHeader::size)
      .checksum();

  // The UDP checksum stays zero, which is "none" for UDP over IPv4 and every receiver accepts. This process's port
  // as source, the peer's as destination: the receiver resolves the sender by the tuple, and its redirect program
  // steers its own port.
  packet.get_header<net::UdpHeader, Headers>()
      .reset()
      .set_source_port(m_port)
      .set_dest_port(remote_port)
      .set_len(packet.size() - net::EthernetHeader::size - net::IpHeader::size);

  const bool sent = m_sockets.front()->tx(packet.to_buffer());
  if (!sent) {
    ++m_stats.send_drops;  // the ring was full after one completion pass: dropped, the frame back in the pool
  }
  return sent;
}

bool Backend::transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) {
  const system::RemoteSystem &remote = m_cluster.remote(peer);
  return send_generic(remote.interface().mac(), remote.interface().default_ip(), remote.port(), packet);
}

bool Backend::transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) {
  // A broadcast frame reaches the peers that bound this process's port, as the UDP backend's datagram does. When the
  // peers' ports differ, one frame per peer at its own port.
  if (m_multicast.mode == MulticastMode::UNICAST_LOOP) {
    return send_loop(packet);
  }
  return send_generic(net::MacAddress::BROADCAST, net::IpAddress::BROADCAST, m_port, packet);
}

/**
 * One frame per remote. The ring takes a frame's ownership, so every remote but the last gets a copy of the packet
 * in a frame of its own, formed and sent at its endpoint. The headers area is copied too, so the frame header that
 * `broadcast` stamped travels with it. The packet itself goes to the last remote. A refused copy counts as the drop
 * it is.
 */
bool Backend::send_loop(net::Packet<mem::ViewBuffer> &packet) {
  const std::span<const system::RemoteSystem> remotes = m_cluster.remotes();
  bool all_sent = true;
  for (std::size_t i = 0; i < remotes.size(); ++i) {
    const system::RemoteSystem &remote = remotes[i];
    if (i + 1 == remotes.size()) {
      all_sent =
          send_generic(remote.interface().mac(), remote.interface().default_ip(), remote.port(), packet) && all_sent;
      break;
    }
    net::Packet<mem::ViewBuffer> copy = create_packet(packet.size() - Headers::size);
    std::memcpy(copy.buffer().data(), packet.buffer().data(), packet.buffer().size());
    all_sent = send_generic(remote.interface().mac(), remote.interface().default_ip(), remote.port(), copy) && all_sent;
  }
  return all_sent;
}

std::size_t Backend::poll(std::size_t max, FrameSink &sink) {
  // The sockets served round-robin from the one after the last poll's first, up to `max` frames in all: no queue
  // starves another under a standing backlog.
  std::size_t delivered = 0;
  const std::size_t sockets = m_sockets.size();
  assert(sockets > 0 && "the constructor opens at least one socket");
  for (std::size_t i = 0; i < sockets && delivered < max; ++i) {
    delivered += m_sockets[(m_next_socket + i) % sockets]->poll(max - delivered, sink);
  }
  m_next_socket = (m_next_socket + 1) % sockets;
  return delivered;
}

int Backend::readiness_fd() const noexcept {
  return m_epoll >= 0 ? m_epoll : m_sockets.front()->fd();
}

void Backend::reap_completions() {
  m_sockets.front()->complete_tx();
}

void Backend::release_slot(std::size_t slot) noexcept {
  m_umem.release_frame(slot * afxdp::Umem::DEFAULT_FRAME_SIZE);
}

bool Backend::arm_readiness() {
  // Before the loop blocks on the socket: the fill ring topped up and the kernel kicked if it asked. A loop that
  // blocks with the kernel waiting for frames it was never told about blocks for good.
  for (const auto &socket : m_sockets) {
    socket->service_fill_ring();
  }

  afxdp::Socket &sender = *m_sockets.front();
  if (!sender.tx_kick_pending()) {
    return false;
  }
  sender.retry_tx_kick();           // the ring drains once the kernel takes the wake-up
  return sender.tx_kick_pending();  // still refused: do not block on a reply to frames still in the ring
}

backends::Offload *Backend::offload() noexcept {
  if (!m_offload) {
    m_offload = std::make_unique<XdpOffload>(m_dispatcher, m_cluster);
  }
  return m_offload.get();
}

Entry Backend::registry_entry() {
  return Entry{
      .kind = Kind::AFXDP,
      .name = "AF_XDP",
      .one_process_per_host = false,  // one process per queue set, decided from the records (\see afxdp_addressable)
      .supported =
          [](const system::System &system) {
            return system.is_af_xdp_supported() && system.is_xdp_supported()
                && system.interface().xdp_support() >= system::XdpSupport::SKB;
          },
      .addressable = &afxdp_addressable,
      .make = [](const BackendContext &context) -> std::unique_ptr<backends::Backend> {
        return std::make_unique<Backend>(context.cluster, context.interface, context.dispatcher,
                                         context.options.afxdp_umem_frames, context.options.queues,
                                         context.options.arena);
      },
      .capabilities = [](const system::LocalSystem &local, const BackendOptions &options) -> std::vector<std::uint8_t> {
        // A node without AF_XDP writes no blob.
        if (!local.is_af_xdp_supported()) {
          return {};
        }

        // The set this node would bind, resolved as the backend resolves it. A request this NIC cannot honour writes
        // no blob either: the backend's constructor throws `ConfigError` (`queues`) when AF_XDP is chosen.
        QueueSet set;
        try {
          set = resolve_queue_set(options.queues, local.interface().ntuple_rule_count().has_value(),
                                  local.interface().rx_queue_count());
        } catch (const Error &) {
          return {};
        }

        local.set_afxdp_queues(set.mask, set.steered);
        std::vector<std::uint8_t> out(AFXDP_BLOB_SIZE, 0);
        out[0] = set.steered ? STEERED_FLAG : 0;
        net::wire::put_u64(out, 1, set.mask);  // the mask after the flag byte, most significant byte first
        return out;
      },
      .parse_capabilities =
          [](system::RemoteSystem &remote, std::span<const std::uint8_t> bytes) {
            if (bytes.size() != AFXDP_BLOB_SIZE) {
              throw ConfigError(
                  ErrorCode::PEER_RECORD,
                  fmt::format("AF_XDP capability blob: expected {} bytes, got {}", AFXDP_BLOB_SIZE, bytes.size()));
            }
            remote.set_afxdp_queues(net::wire::get_u64(bytes, 1), (bytes[0] & STEERED_FLAG) != 0);
          }};
}

}  // namespace commpass::backends::afxdp
