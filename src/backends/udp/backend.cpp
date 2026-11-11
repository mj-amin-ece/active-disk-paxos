#include "backends/udp/backend.h"

#include "backends/payload_limit.h"
#include "backends/port_rule.h"
#include "backends/xdp_offload.h"
#include "discovery/round.h"
#include "net/frame_filter.h"
#include "net/header/frame_header.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fmt/format.h>
#include <sys/socket.h>
#include <utility>
#include <vector>

/*
 * This file holds the UDP backend's paths (layer 7, backends). The constructor sets the socket up, decides the
 * multicast mode and arms the receive slots once. `create_packet` builds a packet in a send slot. `send_to` sends one
 * datagram, and a datagram the kernel refuses for the moment is dropped and counted. The transmits address one peer,
 * the joined group, the broadcast address or every peer in turn. `poll` receives a batch, and `deliver` checks each
 * datagram before the sink gets its frame. `backends/udp/backend.h` states each function's contract.
 */

namespace commpass::backends::udp {

namespace {
/**
 * Warns when the kernel granted less than the request. The kernel stores and reports twice the granted request, so
 * anything below `2 * requested` was clamped by the named sysctl. That is the unprivileged path: SO_RCVBUFFORCE and
 * SO_SNDBUFFORCE are exempt from the caps.
 */
void log_buffer_grant(const char *which, const char *sysctl, int requested, int effective) {
  if (effective < 2 * requested) {
    Logger::get().warning("UDP {} buffer clamped: requested {} B, kernel granted {} B; raise {} or run privileged",
                          which, requested, effective, sysctl);
  } else {
    Logger::get().debug("UDP {} buffer: requested {} B, effective {} B", which, requested, effective);
  }
}
}  // namespace

namespace {
/** A temporary geometry would not outlive the reference the helper returns. */
const mem::ArenaGeometry &checked_geometry(mem::ArenaGeometry &&arena,
                                           const system::NetworkInterface &interface) = delete;

/**
 * The geometry a UDP backend may build, checked before anything is allocated.
 * \throws `ConfigError` (`slot-exceeds-mtu`) when a slot exceeds the interface's MTU.
 */
const mem::ArenaGeometry &checked_geometry(const mem::ArenaGeometry &arena, const system::NetworkInterface &interface) {
  const unsigned mtu = interface.mtu();
  if (arena.slot_bytes > mtu) {
    throw ConfigError(
        ErrorCode::SLOT_EXCEEDS_MTU,
        fmt::format(
            "UDP: a slot of {} bytes exceeds the MTU of {} ({} bytes): a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU",
            arena.slot_bytes, interface.name(), mtu));
  }
  return arena;
}
}  // namespace

Backend::Backend(system::Cluster &cluster, system::NetworkInterface &interface, int socket_buffer_bytes,
                 std::optional<net::IpAddress> multicast_group, std::optional<unsigned> queue,
                 std::function<xdp::Dispatcher &()> dispatcher, const mem::ArenaGeometry &arena)
    : backends::Backend(cluster.self(), cluster.size()), m_cluster(cluster),
      m_arena(checked_geometry(arena, interface)), m_socket(AF_INET, SOCK_DGRAM, 0),
      m_dispatcher(std::move(dispatcher)), m_port(cluster.local().port()), m_multicast{MulticastMode::BROADCAST, {}},
      m_ifindex(static_cast<unsigned>(interface.ifindex())), m_interface(&interface) {
  // One held flag per receive slot of the arena.
  size_held_slots(m_arena.receive_slots());

  // The socket, bound to the data interface and to this process's own port. It is the port discovery bound and the
  // discovery record advertised: one port per process, for the bootstrap and for the data. A second commpass process
  // on this host binds its own and is addressed independently.
  m_socket.bind_to_device(static_cast<unsigned>(interface.ifindex()));
  m_socket.bind(m_port);
  m_socket.set_broadcast(true);

  // The steering rule of the configured queue: the same rule as AF_XDP's, so the kernel processes the port's
  // datagrams on that queue. Without a configured queue there is no rule, and the NIC distributes the datagrams.

  if (queue.has_value()) {
    const PortRule rule = port_rule(m_port);
    m_steering_location = interface.add_ntuple(system::FlowType::UDP_V4, {.udp_ip4_spec = rule.spec},
                                               {.udp_ip4_spec = rule.mask}, static_cast<int>(*queue));
    if (m_steering_location.has_value()) {
      Logger::get().info("UDP: port {} steered to RX queue {} of {} (the rule at location {})", m_port, *queue,
                         interface.name(), *m_steering_location);
    } else {
      Logger::get().warning(
          "UDP: no flow steering on {}: queue {} of the configuration is not steered (the NIC distributes the port's datagrams itself)",
          interface.name(), *queue);
    }
  }

  // The multicast mode, decided cluster-wide from the records.
  std::vector<std::pair<net::Position, std::uint16_t>> peer_ports;
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    peer_ports.emplace_back(remote.position(), remote.port());
  }
  m_multicast = decide_multicast_by_port(multicast_group, m_port, peer_ports);

  // The group, joined on the data interface with the loop off and a TTL of one, which is the link. With the loop off
  // this node gets no copy of its own datagram. A second process on this host listens on another port, and the
  // cluster then takes the unicast loop.
  if (m_multicast.mode == MulticastMode::GROUP) {
    assert(multicast_group.has_value() && "the mode is GROUP only when a group is configured");
    try {
      m_socket.set_multicast_interface(m_ifindex);
      m_socket.set_multicast_ttl(1);
      m_socket.set_multicast_loop(false);
      m_socket.join_multicast(*multicast_group, m_ifindex);
    } catch (const EnvironmentError &e) {
      throw ConfigError(
          ErrorCode::UDP_MULTICAST_GROUP,
          fmt::format("udp_multicast_group {} on {}: {}", multicast_group->to_string(), interface.name(), e.what()));
    }
    m_group = multicast_group;
  }

  // The unicast loop's destinations: every remote's endpoint, built once.
  m_loop_destinations.reserve(cluster.remotes().size());
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    m_loop_destinations.emplace_back(remote.interface().default_ip(), remote.port());
  }

  Logger::get().info("UDP multicast: {}", m_multicast.reason);

  // The socket buffers, sized to hold a burst while the loop is busy. A datagram the kernel drops for want of buffer
  // costs its sender a retransmission timeout. The kernel's default of about 208 KB overflows when many requests and
  // their fan-out replies are in flight at once. `Options::udp_socket_buffer` asks for 16 MB by default, and 0 keeps
  // the kernel's sizes.
  if (socket_buffer_bytes > 0) {
    log_buffer_grant("receive", "net.core.rmem_max", socket_buffer_bytes,
                     m_socket.set_receive_buffer(socket_buffer_bytes));
    log_buffer_grant("send", "net.core.wmem_max", socket_buffer_bytes, m_socket.set_send_buffer(socket_buffer_bytes));
  }

  // The receive slots and their `recvmmsg` headers, armed once (\see m_receive_slots). The kernel writes msg_len and
  // msg_namelen back on every call, and `poll` resets the latter.
  for (std::size_t i = 0; i < RECEIVE_SLOTS; ++i) {
    arm(i);
    m_msgs[i].msg_hdr.msg_name = &m_from[i];
    m_msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
    m_msgs[i].msg_hdr.msg_iov = &m_iov[i];
    m_msgs[i].msg_hdr.msg_iovlen = 1;
  }
}

void Backend::arm(std::size_t index) {
  if (m_arena.free_count<mem::BufferedArena::BufferType::RECEIVE>() == 0) {
    // At a re-arm the header at `index` still points at the slot a routine took and holds. Its length is set to 0
    // before the throw, so a later poll writes nothing into the held slot.
    m_iov[index].iov_len = 0;
    throw ConfigError(
        ErrorCode::CAPACITY,
        fmt::format(
            "UDP: every receive slot is held (the arena's receive pool of {} slots): drop a net::Held, or a larger Options::arena.receive_slots",
            m_arena.receive_slots()));
  }

  m_receive_slots[index] = m_arena.first_available<mem::BufferedArena::BufferType::RECEIVE>();
  m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(m_receive_slots[index]);
  mem::ViewBuffer &slot_bytes = m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(m_receive_slots[index]);
  m_iov[index].iov_base = slot_bytes.data();
  m_iov[index].iov_len = slot_bytes.size();
}

net::Packet<mem::ViewBuffer> Backend::create_packet(net::Position /*peer*/, std::size_t payload_bytes) {
  return create_packet(payload_bytes);  // a datagram's headers name no peer: the address goes to sendto
}

/**
 * A packet in a free send slot: the payload checked against the slot, the slot acquired, the packet's headers
 * zeroed so that `send` stamps them. The frame header has its magic and version set; the tag, sender and length are 0.
 */
net::Packet<mem::ViewBuffer> Backend::create_packet(std::size_t payload_bytes) {
  // The slot is the limit: a payload above it has no buffer to go to. A datagram above the MTU still leaves and is
  // fragmented by the kernel, so the slot, not the MTU, is the UDP limit.
  check_payload(payload_bytes, m_arena.slot_bytes() - Headers::size, "the UDP backend's send slot");
  const std::size_t slot = m_arena.first_available<mem::BufferedArena::BufferType::SEND>();
  auto bytes = m_arena.buffer<mem::BufferedArena::BufferType::SEND>(slot).slice(0, Headers::size + payload_bytes);
  m_arena.acquire<mem::BufferedArena::BufferType::SEND>(slot);
  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(std::move(bytes));
  net::frame_header(packet) = net::FrameHeader{};
  return packet;
}

namespace {
/**
 * Whether `err` is an errno of a `sendto` the kernel refuses for the moment. The cases are a full queue, no buffer,
 * no route, a filter, a link down, a queued ICMP error and a datagram the path cannot carry. The frame is then
 * dropped and counted, since the model is best-effort. Any other errno means the socket is gone under the library
 * (EBADF, ENOTSOCK, EFAULT), and `send_to` throws `EnvironmentError` (`socket-io`).
 */
bool refused_now(int err) noexcept {
  switch (err) {
    case EAGAIN:
#if EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:
#endif
    case ENOBUFS:
    case ENOMEM:
    case ENETUNREACH:
    case EHOSTUNREACH:
    case ENETDOWN:
    case EPERM:
    case ECONNREFUSED:
    case EMSGSIZE: return true;
    default: return false;
  }
}
}  // namespace

bool Backend::send_to(const net::IpAddress &remote_ip, std::uint16_t remote_port,
                      net::Packet<mem::ViewBuffer> &packet) const {
  auto remote_address = net::socket_address(remote_ip, remote_port);
  // MSG_DONTWAIT: a full send buffer is a refusal, not a block of the loop.
  for (int attempt = 0;; ++attempt) {
    if (sendto(m_socket.fd(), packet.buffer().data(), packet.buffer().size(), MSG_DONTWAIT,
               reinterpret_cast<struct sockaddr *>(&remote_address), sizeof(remote_address))
        != -1) {
      return true;
    }
    if (errno == EINTR && attempt == 0) {
      continue;  // a signal: once more, then as a refusal
    }
    if (errno == EINTR || refused_now(errno)) {
      return false;
    }
    throw EnvironmentError(
        ErrorCode::SOCKET_IO,
        fmt::format("UDP: sendto to {}:{} failed: {}", remote_ip.to_string(), remote_port, std::strerror(errno)));
  }
}

Backend::~Backend() {
  // The steering rule goes with the backend. One left behind would steer the datagrams the next process receives on
  // this port to the queue this process chose.
  if (m_steering_location.has_value() && m_interface != nullptr) {
    try {
      m_interface->remove_ntuple(*m_steering_location);
    } catch (const std::exception &e) {
      Logger::get().warning("UDP: the steering rule at location {} on {} was not removed: {}", *m_steering_location,
                            m_interface->name(), e.what());
    }
  }

  if (!m_group.has_value()) {
    return;
  }
  try {
    m_socket.leave_multicast(*m_group, m_ifindex);
  } catch (const std::exception &e) {  // the socket closes with the membership either way
    Logger::get().debug("UDP multicast: leaving {} failed: {}", m_group->to_string(), e.what());
  }
}

/**
 * Finds the packet's slot first: `find_buffer` throws `LogicError` (`foreign-buffer`) for a packet of another arena.
 * A send slot is released on every path out: sent, refused or thrown. A receive slot, which a re-sent frame sits in,
 * is one of the armed receive slots and stays acquired.
 */
bool Backend::send_all(std::span<const std::pair<net::IpAddress, std::uint16_t>> destinations,
                       net::Packet<mem::ViewBuffer> &packet) {
  const auto &[area, slot] = m_arena.find_buffer(packet);
  if (area == mem::BufferedArena::BufferType::RECEIVE && is_held(slot)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "UDP: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            slot));
  }

  bool all_sent = true;
  try {
    for (const auto &[address, port] : destinations) {
      if (!send_to(address, port, packet)) {
        all_sent = false;
        ++m_stats.send_drops;
      }
    }
  } catch (...) {
    if (area == mem::BufferedArena::BufferType::SEND) {
      m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
    }
    throw;
  }

  if (area == mem::BufferedArena::BufferType::SEND) {
    m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
  }
  return all_sent;
}

bool Backend::send_loop(net::Packet<mem::ViewBuffer> &packet) {
  return send_all(m_loop_destinations, packet);
}

bool Backend::transmit(net::Packet<mem::ViewBuffer> &packet) {
  // The mode was decided at construction (\see decide_multicast_by_port).
  switch (m_multicast.mode) {
    case MulticastMode::GROUP:
      assert(m_group.has_value() && "set with the mode, at construction");
      return send_one(*m_group, m_port, packet);
    case MulticastMode::BROADCAST: return transmit_broadcast(packet);
    case MulticastMode::UNICAST_LOOP: return send_loop(packet);
  }
  return false;
}

bool Backend::send_one(const net::IpAddress &remote_ip, std::uint16_t remote_port,
                       net::Packet<mem::ViewBuffer> &packet) {
  const std::array<std::pair<net::IpAddress, std::uint16_t>, 1> destination{{{remote_ip, remote_port}}};
  return send_all(destination, packet);
}

bool Backend::transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) {
  // The port is the remote process's own, read from its discovery record: two peers can share one IP.
  const system::RemoteSystem &remote = m_cluster.remote(peer);
  return send_one(remote.interface().default_ip(), remote.port(), packet);
}

/**
 * One datagram to the limited broadcast address, 255.255.255.255, on this process's own port: what would be one
 * unicast per peer is a single datagram. It reaches the peers that bound the same port. A cluster whose processes
 * bound different ports takes the unicast loop, since no single datagram reaches them all.
 */
bool Backend::transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) {
  if (m_multicast.mode == MulticastMode::UNICAST_LOOP) {
    return send_loop(packet);
  }
  return send_one(net::IpAddress::BROADCAST, m_port, packet);
}

/**
 * Nothing queued, or a signal, ends the poll with nothing delivered. The socket errors the loop survives are counted
 * and deliver nothing: an ICMP error queued on the socket, a link down, no memory for the batch.
 */
std::size_t Backend::poll(std::size_t max, FrameSink &sink) {
  // One syscall per batch: `recvmmsg` with MSG_DONTWAIT returns what is queued, up to the batch, without a trailing
  // EAGAIN probe. The slots and their headers were armed once; only what the kernel writes back is reset.
  const std::size_t batch = std::min(max, RECEIVE_SLOTS);
  if (batch == 0) {
    return 0;
  }
  for (std::size_t i = 0; i < batch; ++i) {
    m_msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
  }

  const int received_count =
      ::recvmmsg(m_socket.fd(), m_msgs.data(), static_cast<unsigned>(batch), MSG_DONTWAIT, nullptr);
  if (received_count < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      return 0;  // nothing queued, or a signal
    }
    if (errno == ECONNREFUSED || errno == ENETDOWN || errno == ENOMEM || errno == ENOBUFS) {
      ++m_stats.receive_errors;
      return 0;
    }
    throw EnvironmentError(ErrorCode::SOCKET_IO, fmt::format("UDP: recvmmsg failed: {}", std::strerror(errno)));
  }

  std::size_t delivered = 0;
  // The count is not negative here, since the error returned above: the cast is exact.
  // NOLINTNEXTLINE(modernize-use-integer-sign-comparison)
  for (std::size_t i = 0; i < static_cast<std::size_t>(received_count); ++i) {
    delivered += deliver(i, m_from[i], m_msgs[i].msg_len, sink);
  }
  return delivered;
}

int Backend::readiness_fd() const noexcept {
  return m_socket.fd();
}

void Backend::release_slot(std::size_t slot) noexcept {
  m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(slot);
}

async::Policy Backend::idle_policy() const noexcept {
  return async::Policy::BALANCED;
}

/**
 * The checks a datagram passes before it is a frame:
 * - its source address and port are a peer's endpoint;
 * - its bytes classify as a frame;
 * - the frame header's sender is the endpoint's position.
 * The frame handed to the sink has exactly the length its header names.
 */
std::size_t Backend::deliver(std::size_t index, const sockaddr_in &from, std::size_t received, FrameSink &sink) {
  const std::size_t slot = m_receive_slots[index];
  mem::ViewBuffer &slot_bytes = m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(slot);

  // The source check. A datagram from outside the cluster is dropped, not fatal. So is this node's own broadcast:
  // Linux loops a broadcast back to the sockets of the sending host, and no remote has this node's endpoint. The
  // sender is the pair: with several processes on a host, the IP names the machine and the port the process.
  const auto source_ip = net::IpAddress::from_network_u32(from.sin_addr.s_addr);
  const auto source_port = static_cast<std::uint16_t>(ntohs(from.sin_port));
  const auto position = m_cluster.discovered_position(source_ip, source_port);
  if (!position.has_value()) {
    ++m_stats.foreign;
    return 0;
  }

  // The classification. A bootstrap straggler and anything that is no frame are counted and dropped. Each backend
  // keeps a switch of its own on `net::classify`. Where the bytes sit and what a drop costs differ per backend, and a
  // shared helper would add a call per frame.
  switch (net::classify(slot_bytes.data(), received, m_cluster.size())) {
    case net::FrameKind::FRAME: break;
    case net::FrameKind::STRAGGLER:
      // A peer still in discovery that missed this node's record asks again on the port the data plane shares with
      // the bootstrap. It is answered with the record discovery sent, as an exchange round answers; the first byte
      // tells the two apart. Without the answer it would ask forever and the cluster it belongs to would wait on it
      // forever.
      ++m_stats.stragglers;
      if (m_cluster.local_record().has_value()
          && discovery::is_late_hello(std::span<const std::uint8_t>(slot_bytes.data(), received))
          && !discovery::answer_late_hello(m_socket.fd(), from, *m_cluster.local_record())) {
        Logger::get().debug("UDP: could not answer a late discovery hello from {}:{}; it will ask again",
                            source_ip.to_string(), source_port);
      }
      return 0;
    case net::FrameKind::FOREIGN: ++m_stats.foreign; return 0;
  }

  // The sender check. The header is copied out of the slot, whose bytes `net::classify` checked. A header that names
  // another position than the endpoint's is a forged sender: dropped, not asserted.
  net::FrameHeader header;
  std::memcpy(&header, slot_bytes.data(), net::FrameHeader::size);
  if (header.sender() != *position) {
    ++m_stats.foreign;
    return 0;
  }

  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(slot_bytes.slice(0, Headers::size + header.length()));
  net::Frame<> frame = frame_for(header.sender(), packet, slot);
  sink(frame);
  if (consumed(frame)) {
    arm(index);  // the slot is the holder's until its Held dies: a fresh one takes its place in the armed set
  }
  return 1;  // the slot stays armed for the next poll, unless it was taken
}

backends::Offload *Backend::offload() noexcept {
  if (!m_dispatcher) {
    return nullptr;  // built without the interface's dispatcher: no offload
  }
  if (!m_offload) {
    m_offload = std::make_unique<XdpOffload>(m_dispatcher, m_cluster);
  }
  return m_offload.get();
}

Entry Backend::registry_entry() {
  return Entry{.kind = Kind::UDP,
               .name = "UDP",
               .one_process_per_host = false,
               .supported = [](const system::System & /*any host*/) { return true; },
               .addressable = [](const system::System & /*local*/,
                                 std::span<const system::RemoteSystem> /*remotes*/) { return true; },
               .make = [](const BackendContext &context) -> std::unique_ptr<backends::Backend> {
                 return std::make_unique<Backend>(context.cluster, context.interface, context.options.udp_socket_buffer,
                                                  context.options.udp_multicast_group, context.options.queue,
                                                  context.dispatcher, context.options.arena);
               }};
}

}  // namespace commpass::backends::udp
