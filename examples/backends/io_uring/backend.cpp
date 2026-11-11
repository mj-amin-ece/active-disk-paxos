#include "io_uring/backend.h"

#include "backends/payload_limit.h"
#include "discovery/round.h"
#include "net/frame.h"
#include "net/frame_filter.h"
#include "net/packet.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cerrno>
#include <cstring>
#include <fmt/format.h>
#include <span>
#include <sys/eventfd.h>
#include <unistd.h>

/*
 * The io_uring example backend's paths: the ring and the eventfd, the posted receives, a send as a submission whose
 * completion frees its slot, the completions reaped in `poll`. The receive path is modelled on the UDP backend's
 * `deliver`; every header used here is an installed one.
 */

namespace examples::uring {

using namespace commpass;  // the library's names unqualified, as every example's

namespace {
/** The low bits of a completion's user data that hold the operation's index; the kind sits above them. */
constexpr std::uint64_t INDEX_BITS = 32;

/** A submission's user data: the operation's kind in the high half, its index in the low `INDEX_BITS` bits. */
std::uint64_t user_data(std::uint64_t kind, std::size_t index) noexcept {
  return (kind << INDEX_BITS) | static_cast<std::uint64_t>(index);
}

/** Whether `err` is an errno of a send that is refused while the socket is sound. The causes are a full queue, no
 * buffer, no route, a filter, a dead link and a datagram too large for the path. Such a drop is counted without a
 * warning. The list is the UDP backend's. */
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

bool Backend::probe(unsigned entries) noexcept {
  struct io_uring ring{};
  if (io_uring_queue_init(entries, &ring, 0) < 0) {
    return false;
  }
  io_uring_queue_exit(&ring);
  return true;
}

bool Backend::kernel_has_io_uring() noexcept {
  static const bool KERNEL_HAS_A_RING = probe(RING_ENTRIES);
  return KERNEL_HAS_A_RING;
}

Backend::Backend(system::Cluster &cluster, system::NetworkInterface &interface, int socket_buffer_bytes,
                 const mem::ArenaGeometry &arena)
    : backends::Backend(cluster.self(), cluster.size()), m_cluster(cluster), m_arena(arena),
      m_socket(AF_INET, SOCK_DGRAM, 0), m_port(cluster.local().port()), m_outstanding(arena.send_slots, 0) {
  if (arena.slot_bytes > interface.mtu()) {
    throw ConfigError(ErrorCode::SLOT_EXCEEDS_MTU,
                      fmt::format("IO_URING: a slot of {} bytes exceeds the MTU of {} ({} bytes)", arena.slot_bytes,
                                  interface.name(), interface.mtu()));
  }
  size_held_slots(arena.receive_slots);

  // The socket, bound to the data interface.
  m_socket.bind_to_device(static_cast<unsigned>(interface.ifindex()));
  m_socket.bind(m_port);  // the process's own port: the one discovery bound and the record advertised
  if (socket_buffer_bytes > 0) {
    (void) m_socket.set_receive_buffer(socket_buffer_bytes);
    (void) m_socket.set_send_buffer(socket_buffer_bytes);
  }

  // The ring, and the eventfd it will signal.
  if (const int rc = io_uring_queue_init(RING_ENTRIES, &m_ring, 0); rc < 0) {
    throw EnvironmentError(ErrorCode::SOCKET_IO,
                           fmt::format("io_uring: the ring cannot be set up: {}", std::strerror(-rc)));
  }
  m_eventfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (m_eventfd < 0) {
    io_uring_queue_exit(&m_ring);
    throw EnvironmentError(ErrorCode::SOCKET_IO, fmt::format("io_uring: no eventfd: {}", std::strerror(errno)));
  }

  // Every completion signals the descriptor, a send's own included. Such a wake delivers no frame and the loop waits
  // through it, which the readiness contract allows. The asynchronous-only registration is not used. The kernel
  // signals that one from an io-wq worker alone, and a receive armed on a socket completes through task-work in the
  // task's own context. With it, a loop blocked on the descriptor would never wake.
  if (const int rc = io_uring_register_eventfd(&m_ring, m_eventfd); rc < 0) {
    close(m_eventfd);
    io_uring_queue_exit(&m_ring);
    throw EnvironmentError(ErrorCode::SOCKET_IO,
                           fmt::format("io_uring: the eventfd cannot be registered: {}", std::strerror(-rc)));
  }

  m_loop_destinations.reserve(cluster.remotes().size());
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    m_loop_destinations.emplace_back(remote.interface().default_ip(), remote.port());
  }

  // The posted receives: one RECEIVE slot each, armed for the backend's life.
  for (std::size_t i = 0; i < POSTED_RECEIVES; ++i) {
    m_receives[i].slot = m_arena.first_available<mem::BufferedArena::BufferType::RECEIVE>();
    m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(m_receives[i].slot);
    post_receive(i);
  }
  submit();

  Logger::get().info("IO_URING: a ring of {} entries on port {} of {}, {} receives posted", RING_ENTRIES, m_port,
                     interface.name(), POSTED_RECEIVES);
}

Backend::~Backend() {
  io_uring_queue_exit(&m_ring);  // cancels the submissions in flight
  if (m_eventfd >= 0) {
    close(m_eventfd);
  }
}

void Backend::post_receive(std::size_t index) {
  Receive &receive = m_receives[index];
  mem::ViewBuffer &slot_bytes = m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(receive.slot);
  receive.iov.iov_base = slot_bytes.data();
  receive.iov.iov_len = slot_bytes.size();
  receive.hdr = msghdr{};
  receive.hdr.msg_name = &receive.from;
  receive.hdr.msg_namelen = sizeof(sockaddr_in);
  receive.hdr.msg_iov = &receive.iov;
  receive.hdr.msg_iovlen = 1;

  io_uring_sqe *sqe = io_uring_get_sqe(&m_ring);
  if (sqe == nullptr) {
    throw EnvironmentError(ErrorCode::SOCKET_IO, "io_uring: no submission entry for a receive (the ring is full)");
  }
  io_uring_prep_recvmsg(sqe, m_socket.fd(), &receive.hdr, 0);
  io_uring_sqe_set_data64(sqe, user_data(static_cast<std::uint64_t>(OpKind::RECEIVE), index));
  ++m_pending;
}

void Backend::submit() {
  if (m_pending == 0) {
    return;
  }
  const int rc = io_uring_submit(&m_ring);
  if (rc < 0) {
    throw EnvironmentError(ErrorCode::SOCKET_IO, fmt::format("io_uring: submit failed: {}", std::strerror(-rc)));
  }
  m_pending = 0;
}

net::Packet<mem::ViewBuffer> Backend::create_packet(net::Position /*peer*/, std::size_t payload_bytes) {
  return create_packet(payload_bytes);  // a datagram's headers name no peer: the address goes with the submission
}

net::Packet<mem::ViewBuffer> Backend::create_packet(std::size_t payload_bytes) {
  backends::check_payload(payload_bytes, m_arena.slot_bytes() - Headers::size, "the io_uring backend's send slot");
  const std::size_t slot = m_arena.first_available<mem::BufferedArena::BufferType::SEND>();
  auto bytes = m_arena.buffer<mem::BufferedArena::BufferType::SEND>(slot).slice(0, Headers::size + payload_bytes);
  m_arena.acquire<mem::BufferedArena::BufferType::SEND>(slot);
  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(std::move(bytes));
  net::frame_header(packet) = net::FrameHeader{};
  return packet;
}

bool Backend::submit_send(const net::IpAddress &address, std::uint16_t port, net::Packet<mem::ViewBuffer> &packet) {
  const auto [area, slot] = m_arena.find_buffer(packet);  // a foreign buffer is refused here (`foreign-buffer`)
  if (area == mem::BufferedArena::BufferType::RECEIVE && is_held(slot)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "IO_URING: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            slot));
  }

  std::size_t send_slot = slot;
  mem::ViewBuffer bytes = packet.buffer().slice(0, packet.size());
  if (area != mem::BufferedArena::BufferType::SEND) {
    // A received frame re-sent (an ack) is copied into a SEND slot. The receive slot goes back to the ring as soon as
    // the frame was delivered, and a submitted buffer must hold until its completion.
    send_slot = m_arena.first_available<mem::BufferedArena::BufferType::SEND>();
    mem::ViewBuffer &copy = m_arena.buffer<mem::BufferedArena::BufferType::SEND>(send_slot);
    std::memcpy(copy.data(), bytes.data(), bytes.size());
    m_arena.acquire<mem::BufferedArena::BufferType::SEND>(send_slot);
    bytes = copy.slice(0, bytes.size());
  }

  // The send needs a free operation and a free ring entry.
  Send *const free_op = std::ranges::find_if(m_sends, [](const Send &send) { return !send.busy; });
  io_uring_sqe *sqe = free_op == m_sends.end() ? nullptr : io_uring_get_sqe(&m_ring);
  if (sqe == nullptr) {
    ++m_stats.send_drops;  // no op or no ring entry free now: a refusal, as a full socket buffer is for sendto
    // A copy made for this send goes back at once. The caller's own SEND slot is released by the caller, once
    // (`release_unsent`): a broadcast is refused once per peer, and the slot must not be released per refusal.
    if (area != mem::BufferedArena::BufferType::SEND) {
      m_arena.release<mem::BufferedArena::BufferType::SEND>(send_slot);
    }
    return false;
  }

  Send &send = *free_op;
  send.busy = true;
  send.slot = send_slot;
  send.to = net::socket_address(address, port);
  send.iov.iov_base = bytes.data();
  send.iov.iov_len = bytes.size();
  send.hdr = msghdr{};
  send.hdr.msg_name = &send.to;
  send.hdr.msg_namelen = sizeof(sockaddr_in);
  send.hdr.msg_iov = &send.iov;
  send.hdr.msg_iovlen = 1;

  io_uring_prep_sendmsg(sqe, m_socket.fd(), &send.hdr, MSG_DONTWAIT);
  io_uring_sqe_set_data64(
      sqe, user_data(static_cast<std::uint64_t>(OpKind::SEND), static_cast<std::size_t>(free_op - m_sends.begin())));
  ++m_outstanding[send_slot];
  ++m_pending;
  return true;
}

void Backend::release_unsent(const net::Packet<mem::ViewBuffer> &packet) {
  const auto [area, slot] = m_arena.find_buffer(packet);
  if (area == mem::BufferedArena::BufferType::SEND && m_outstanding[slot] == 0) {
    m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
  }
}

bool Backend::transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) {
  const system::RemoteSystem &remote = m_cluster.remote(peer);
  const bool accepted = submit_send(remote.interface().default_ip(), remote.port(), packet);
  if (!accepted) {
    release_unsent(packet);
  }
  submit();
  return accepted;
}

bool Backend::transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) {
  bool all_sent = true;
  for (const auto &[address, port] : m_loop_destinations) {
    if (!submit_send(address, port, packet)) {
      all_sent = false;
    }
  }

  // Refused for every peer: no completion will release the slot, so it goes back here. A send that was taken for
  // one peer keeps the slot until its completion.
  if (!all_sent) {
    release_unsent(packet);
  }
  submit();
  return all_sent;
}

void Backend::complete_send(std::size_t index, int result) {
  Send &send = m_sends.at(index);
  if (result < 0 && !refused_now(-result) && -result != ECANCELED) {
    Logger::get().warning("IO_URING: a send completed with {}", std::strerror(-result));
  }
  if (result < 0) {
    ++m_stats.send_drops;
  }

  send.busy = false;
  if (m_outstanding[send.slot] > 0) {
    --m_outstanding[send.slot];
    if (m_outstanding[send.slot] == 0) {
      m_arena.release<mem::BufferedArena::BufferType::SEND>(send.slot);
    }
  }
}

void Backend::replace_taken_slot(Receive &receive) {
  if (m_arena.free_count<mem::BufferedArena::BufferType::RECEIVE>() == 0) {
    throw ConfigError(
        ErrorCode::CAPACITY,
        fmt::format(
            "IO_URING: every receive slot is held (the arena's receive pool of {} slots): drop a net::Held, or a larger Options::arena.receive_slots",
            m_arena.receive_slots()));
  }
  receive.slot = m_arena.first_available<mem::BufferedArena::BufferType::RECEIVE>();
  m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(receive.slot);
}

std::size_t Backend::deliver(Receive &receive, std::size_t received, backends::FrameSink &sink) {
  mem::ViewBuffer &slot_bytes = m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(receive.slot);
  const auto source_ip = net::IpAddress::from_network_u32(receive.from.sin_addr.s_addr);
  const auto source_port = static_cast<std::uint16_t>(ntohs(receive.from.sin_port));
  const auto position = m_cluster.discovered_position(source_ip, source_port);
  if (!position.has_value()) {
    ++m_stats.foreign;
    return 0;
  }

  // Every backend keeps its own switch on `net::classify`. This one reads the bytes a completion left in the
  // receive's slot.
  switch (net::classify(slot_bytes.data(), received, m_cluster.size())) {
    case net::FrameKind::FRAME: break;
    case net::FrameKind::STRAGGLER:
      ++m_stats.stragglers;
      if (m_cluster.local_record().has_value()
          && discovery::is_late_hello(std::span<const std::uint8_t>(slot_bytes.data(), received))
          && !discovery::answer_late_hello(m_socket.fd(), receive.from, *m_cluster.local_record())) {
        Logger::get().debug("IO_URING: could not answer a late discovery hello from {}:{}; it will ask again",
                            source_ip.to_string(), source_port);
      }
      return 0;
    case net::FrameKind::FOREIGN: ++m_stats.foreign; return 0;
  }

  // The header must name the member the datagram came from.
  net::FrameHeader header;
  std::memcpy(&header, slot_bytes.data(), net::FrameHeader::size);
  if (header.sender() != *position) {
    ++m_stats.foreign;
    return 0;
  }

  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(slot_bytes.slice(0, Headers::size + header.length()));
  net::Frame<> frame = frame_for(header.sender(), packet, receive.slot);
  sink(frame);
  if (consumed(frame)) {
    // The slot is the holder's until its Held dies: a fresh one takes its place under this receive.
    replace_taken_slot(receive);
  }
  return 1;
}

std::size_t Backend::complete_receive(std::size_t index, int result, backends::FrameSink &sink) {
  Receive &receive = m_receives.at(index);
  std::size_t delivered = 0;
  if (result >= 0) {
    delivered = deliver(receive, static_cast<std::size_t>(result), sink);
  } else if (-result != ECANCELED) {
    ++m_stats.receive_errors;
  }
  post_receive(index);  // the slot goes back to the ring after the frame was delivered
  return delivered;
}

std::size_t Backend::poll(std::size_t max, backends::FrameSink &sink) {
  std::size_t delivered = 0;
  std::size_t reaped = 0;
  io_uring_cqe *cqe = nullptr;
  while (delivered < max && io_uring_peek_cqe(&m_ring, &cqe) == 0) {
    const std::uint64_t data = io_uring_cqe_get_data64(cqe);
    const int result = cqe->res;
    io_uring_cqe_seen(&m_ring, cqe);
    ++reaped;

    // The user data taken apart (`user_data`): the kind from the high half, the index from the low `INDEX_BITS` bits.
    const auto kind = static_cast<OpKind>(data >> INDEX_BITS);
    const auto index = static_cast<std::size_t>(data & ((std::uint64_t{1} << INDEX_BITS) - 1));
    if (kind == OpKind::RECEIVE) {
      delivered += complete_receive(index, result, sink);
    } else {
      complete_send(index, result);
    }
  }

  if (reaped > 0) {
    submit();  // the re-posted receives
  }
  return delivered;
}

bool Backend::arm_readiness() {
  submit();
  return io_uring_cq_ready(&m_ring) > 0;
}

void Backend::acknowledge_readiness() {
  std::uint64_t count = 0;
  // The read fails with EAGAIN when nothing was signalled, and there is nothing to drain. Any other failure of the
  // eventfd is counted as a receive error. The result is read in every case: a fortified release build warns about an
  // unused one.
  const ssize_t drained = read(m_eventfd, &count, sizeof(count));
  if (drained < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
    ++m_stats.receive_errors;
  }
}

backends::Entry Backend::registry_entry() {
  return backends::Entry{
      .kind = KIND,
      .name = NAME,
      .one_process_per_host = false,
      .supported = [](const system::System &system) { return !system.interface().local() || kernel_has_io_uring(); },
      .addressable = [](const system::System & /*local*/,
                        std::span<const system::RemoteSystem> /*remotes*/) { return true; },
      .make = [](const backends::BackendContext &context) -> std::unique_ptr<backends::Backend> {
        return std::make_unique<Backend>(context.cluster, context.interface, context.options.udp_socket_buffer,
                                         context.options.arena);
      }};
}

}  // namespace examples::uring
