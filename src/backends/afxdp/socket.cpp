#include "backends/afxdp/socket.h"

#include "backends/afxdp/backend.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>

/*
 * This file holds the AF_XDP socket's paths (layer 7, backends). The constructor creates the socket on its queue and
 * enters it in the redirect map. `kick` sends the TX wake-up and retries one the kernel refused. `complete_tx` reaps
 * the completion ring into the pool, and `tx` puts a frame on the TX ring. `poll` drains the RX ring in a batch.
 * `deliver_or_drop` checks and delivers each frame. The frames go back on the fill ring, and `replenish_fill_ring`
 * tops it up from the pool. `backends/afxdp/socket.h` states each function's contract.
 */

namespace commpass::backends::afxdp {

Socket::Socket(system::Cluster &cluster, const system::NetworkInterface &interface, std::uint32_t if_queue,
               int bpf_map_fd, Umem &umem, backends::Backend::Stats &stats, Backend &owner, Rings rings,
               std::uint32_t fill_target)
    : m_cluster(cluster), m_interface(interface), m_umem(umem), m_stats(stats), m_owner(owner), m_queue(if_queue),
      m_fill_ring(rings == Rings::UMEM ? &umem.fill_ring() : &m_own_fill_ring),
      m_completion_ring(rings == Rings::UMEM ? &umem.completion_ring() : &m_own_completion_ring),
      m_fill_target(fill_target), m_socket(nullptr, ::xsk_socket__delete) {
  const struct xsk_socket_config config{
      // The RX ring is the receive backlog: the redirect drops when it is full, however many fill frames are posted.
      // It is sized to the posted half of the UMEM, a power of two by the UMEM's own validation. So
      // `Options::afxdp_umem_frames` scales the whole receive path.
      .rx_size = umem.slot_count() / 2,
      .tx_size = XSK_RING_PROD__DEFAULT_NUM_DESCS,
      .libbpf_flags = XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD,
      .xdp_flags = XDP_FLAGS | static_cast<std::uint32_t>(interface.xdp_support()),
      .bind_flags = BIND_FLAGS,
  };

  struct xsk_socket *socket = nullptr;
  // The first socket of the set binds the UMEM's own fill and completion rings. Another shares the UMEM and gets
  // rings of its own: one UMEM, a socket per queue.
  const int created = rings == Rings::UMEM
      ? ::xsk_socket__create(&socket, interface.name().c_str(), if_queue, umem.raw().get(), &m_rx, &m_tx, &config)
      : ::xsk_socket__create_shared(&socket, interface.name().c_str(), if_queue, umem.raw().get(), &m_rx, &m_tx,
                                    &m_own_fill_ring, &m_own_completion_ring, &config);
  if (created < 0) {
    throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                           fmt::format("AF_XDP: the socket on queue {} of {} could not be created: {}", if_queue,
                                       interface.name(), std::strerror(-created)));
  }

  m_socket.reset(socket);

  // The redirect program steers the process's frames into the XSK map; this socket is the map's entry for its queue.
  if (::xsk_socket__update_xskmap(m_socket.get(), bpf_map_fd) < 0) {
    throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to update the XSK map (xsk_socket__update_xskmap)");
  }

  int broadcast_active = 1;
  if (::setsockopt(::xsk_socket__fd(m_socket.get()), SOL_SOCKET, SO_BROADCAST, &broadcast_active,
                   sizeof(broadcast_active))
      < 0) {
    throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to set broadcast option");
  }

  service_fill_ring();  // this socket's share of the receive frames, posted before the first frame can arrive
}

/**
 * Sends the TX wake-up, a zero-length `sendto`, unless it is not needed or not yet due. No call is made when no retry
 * is pending and the ring does not ask for a wake-up: a zero-copy socket with the driver awake. No call is made
 * either while a retry is pending and `KICK_RETRY_EVERY` has not passed since the last failed call.
 *
 * The completion ring's producer index is read, then `sendto` is called. A call that succeeds clears the pending
 * retry and ends the refusal streak. A call that fails with an errno outside `KICK_REFUSALS` throws: the socket is
 * gone under the library. A failure with EAGAIN, EBUSY, ENOBUFS or ENETDOWN leaves a retry pending, due
 * `KICK_RETRY_EVERY` later.
 *
 * Such a failure is then told apart by the producer index. If the index moved during the call, the kernel took a
 * batch and more is waiting: this is no refusal, and the retry hands the rest over. A copy-mode socket's kernel takes
 * one batch of the ring per call (32 frames, `TX_BATCH_SIZE` in Linux 6.8) and says EAGAIN for the rest. It publishes
 * its consumer index only once its view of the ring ran dry, so the batch shows on the completion ring alone. Calling
 * `sendto` again at once whenever the index moved would be a syscall storm under a busy queue: completions land
 * during a call whenever the device drains at all.
 *
 * If nothing completed during the call, the wake-up was refused: the device's queue stopped, a buffer short, the link
 * in a flap. The refusal is counted once per streak. A streak that lasts `KICK_REFUSED_WARN_AFTER` is logged once at
 * WARNING.
 */
void Socket::kick() {
  if (!m_tx_kick_pending && xsk_ring_prod__needs_wakeup(&m_tx) == 0) {
    return;  // zero-copy with the driver awake: no syscall
  }
  const auto now = std::chrono::steady_clock::now();
  if (m_tx_kick_pending && now < m_kick_retry_at) {
    return;  // refused or paced a moment ago: not before its time (the loop keeps polling meanwhile)
  }

  // The wake-up, between two reads of the completion ring's producer index.
  const std::uint32_t *completions = m_completion_ring->producer;  // the kernel's, one per frame it finished with
  const std::uint32_t completed_before = __atomic_load_n(completions, __ATOMIC_ACQUIRE);
  const long sent = ::sendto(::xsk_socket__fd(m_socket.get()), nullptr, 0, MSG_DONTWAIT, nullptr, 0);
  if (sent >= 0) {
    m_tx_kick_pending = false;
    m_kick_refused = false;
    m_kick_streak_warned = false;
    return;
  }

  // The call failed. An errno outside the refusals is the socket gone; a refusal leaves a retry pending.
  if (std::ranges::find(KICK_REFUSALS, errno) == KICK_REFUSALS.end()) {
    throw EnvironmentError(ErrorCode::SOCKET_IO, "Failed to complete tx");
  }
  m_last_kick_errno = errno;
  m_tx_kick_pending = true;
  m_kick_retry_at = now + KICK_RETRY_EVERY;

  if (__atomic_load_n(completions, __ATOMIC_ACQUIRE) != completed_before) {
    m_kick_refused = false;  // a batch taken and more waiting: the next poll hands the rest over
    return;
  }

  // Nothing completed during the call, so the wake-up was refused. The descriptors stay in the ring, and the socket
  // asks again at its next poll and before the loop blocks (\see m_tx_kick_pending).
  if (!m_kick_refused) {
    ++m_stats.tx_wakeups_refused;  // counted once per streak, however many retries it takes
    m_kick_refused = true;
    m_kick_refused_since = now;
  }

  if (!m_kick_streak_warned && now - m_kick_refused_since >= KICK_REFUSED_WARN_AFTER) {
    // Once per streak, at a level the release default shows. A wake-up refused for this long is a link down or a
    // queue stuck, not a flap. The frames wait in the ring and the loop spins on the retry instead of blocking until
    // the kernel takes it; with EBUSY the device dropped them instead.
    m_kick_streak_warned = true;
    Logger::get().warning(
        "AF_XDP: the TX wake-up has been refused for {} ms (errno {}); frames wait in the ring and the loop polls instead of blocking until the kernel takes them",
        std::chrono::duration_cast<std::chrono::milliseconds>(now - m_kick_refused_since).count(), errno);
  }
}

void Socket::rx_wakeup() {
  const long received = ::recvfrom(::xsk_socket__fd(m_socket.get()), nullptr, 0, MSG_DONTWAIT, nullptr, nullptr);
  if (received < 0 && std::ranges::find(RX_WAKEUP_REFUSALS, errno) == RX_WAKEUP_REFUSALS.end()) {
    throw EnvironmentError(ErrorCode::SOCKET_IO,
                           fmt::format("AF_XDP: the fill ring's wake-up failed: {}", std::strerror(errno)));
  }
  ++m_stats.rx_wakeups;
}

xdp_statistics Socket::statistics() const {
  xdp_statistics counters{};
  socklen_t length = sizeof(counters);
  if (::getsockopt(::xsk_socket__fd(m_socket.get()), SOL_XDP, XDP_STATISTICS, &counters, &length) != 0) {
    throw EnvironmentError(ErrorCode::SOCKET_IO,
                           fmt::format("AF_XDP: XDP_STATISTICS failed: {}", std::strerror(errno)));
  }
  return counters;
}

Socket::~Socket() {
  try {
    const xdp_statistics counters = statistics();

    // A straggler or a foreign frame is a normal start-up event: it is in the text and does not raise the level.
    const bool dropped = counters.rx_dropped != 0 || counters.rx_invalid_descs != 0 || counters.rx_ring_full != 0
        || counters.rx_fill_ring_empty_descs != 0 || m_stats.tx_wakeups_refused != 0;
    const auto line = fmt::format(
        "AF_XDP statistics: {} frame(s) dropped, {} invalid RX descriptor(s), {} invalid TX descriptor(s), {} dropped on a full RX ring, {} fill ring found empty, {} TX ring found empty; {} fill ring wake-up(s) sent, {} TX wake-up(s) refused (last errno {}), {} foreign frame(s) and {} straggler(s) dropped by the backend",
        counters.rx_dropped, counters.rx_invalid_descs, counters.tx_invalid_descs, counters.rx_ring_full,
        counters.rx_fill_ring_empty_descs, counters.tx_ring_empty_descs, m_stats.rx_wakeups, m_stats.tx_wakeups_refused,
        m_last_kick_errno, m_stats.foreign, m_stats.stragglers);

    // A frame the kernel dropped is what a lost reply looks like from the receiver: logged at WARNING, which the
    // default level shows.
    if (dropped) {
      Logger::get().warning("{}", line);
    } else {
      Logger::get().debug("{}", line);
    }
  } catch (const std::exception &e) {  // a destructor says what it can
    Logger::get().debug("AF_XDP statistics unavailable: {}", e.what());
  }
}

/** Kicks the kernel first (it sends what is in the TX ring), then returns every completed frame to the pool. */
void Socket::complete_tx() {
  kick();

  std::uint32_t completion_index = 0;
  const std::uint32_t completed =
      ::xsk_ring_cons__peek(m_completion_ring, XSK_RING_CONS__DEFAULT_NUM_DESCS, &completion_index);
  if (completed == 0) {
    return;
  }

  for (std::uint32_t i = 0; i < completed; i++) {
    m_umem.release_frame(*::xsk_ring_cons__comp_addr(m_completion_ring, completion_index++));
  }
  xsk_ring_cons__release(m_completion_ring, completed);
}

void Socket::wait_for_free_frame() {
  for (std::uint64_t spin = 0; m_umem.free_frames() == 0; ++spin) {
    m_owner.reap_completions();  // the wake-up (retried if refused), then the completions, on the socket that sends
    if (spin > FRAME_WAIT_SPINS) {
      throw ConfigError(ErrorCode::CAPACITY, "UMEM frame pool exhausted");
    }
  }
}

std::uint64_t Socket::replacement_frame() {
  if (m_umem.free_frames() == 0) {
    m_owner.reap_completions();  // the sending socket's completions: the pool is the set's
  }
  // Throws "UMEM frame pool exhausted" if nothing came back, as wait_for_free_frame does.
  return m_umem.acquire_frame();
}

/**
 * One descriptor reserved on the TX ring (after one completion pass when the ring is full), the frame's UMEM offset
 * and length written into it. The descriptor submitted, the kernel woken when it asks. A frame the receive callback
 * in progress is sending is remembered, so that the receive path does not repost it to the fill ring.
 */
bool Socket::tx(mem::ViewBuffer buffer) {
  if (!buffer.in(m_umem.buffer())) {
    // The ownership rule: a frame comes from this socket's UMEM, through the backend's create_packet; a foreign
    // buffer is refused, not copied into a fresh frame.
    throw LogicError(
        ErrorCode::FOREIGN_BUFFER,
        "AF_XDP: the buffer to transmit is not a frame of this socket's UMEM (create the packet with the backend that sends it)");
  }

  std::uint32_t tx_index = 0;
  std::uint32_t reserved = xsk_ring_prod__reserve(&m_tx, 1, &tx_index);
  if (reserved != 1) {
    complete_tx();  // a full ring: one completion pass, then one more try
    reserved = xsk_ring_prod__reserve(&m_tx, 1, &tx_index);
    if (reserved != 1) {
      // The transmit ring is full after one completion pass: the backend refuses the frame now. The frame goes back
      // to the pool unless it is the receive frame of the callback in progress, which the receive path reposts
      // itself; the backend counts the drop.
      const std::uint64_t address = m_umem.offset_of(buffer.data());
      if (Umem::frame_base(address) != m_owner.m_rx_frame_in_callback) {
        m_umem.release_frame(address);
      }
      return false;
    }
  }

  xdp_desc *descriptor = xsk_ring_prod__tx_desc(&m_tx, tx_index);
  descriptor->addr = m_umem.offset_of(buffer.data());
  descriptor->len = buffer.size();
  if (Umem::frame_base(descriptor->addr) == m_owner.m_rx_frame_in_callback) {
    m_owner.m_rx_frame_sent = true;  // the receive path will not repost this frame
  }
  xsk_ring_prod__submit(&m_tx, 1);

  // The kernel is woken to drain the TX ring only when the ring's flags ask for it (XDP_RING_NEED_WAKEUP). Without
  // the gate the wake-up adds a `sendto` per send even on a zero-copy socket that needs none. Without any wake-up the
  // descriptor sits in the ring indefinitely on a copy-mode socket (the virtio and mlx4 drivers). The bind-time
  // XDP_USE_NEED_WAKEUP flag makes the query meaningful. One kick per send, then the completions: a second,
  // unconditional `sendto` would be a syscall per send for nothing.
  complete_tx();
  return true;
}

/**
 * A refused wake-up is retried first. Then one peek of up to `min(max, MAX_BATCH_SIZE)` descriptors, each frame
 * delivered or dropped, and each frame's fill-ring slot filled. The slot takes the frame itself in the healthy case
 * (the direct repost, reserved all-or-nothing before the batch). It takes a fresh frame when the sink sent or took
 * the frame: the TX ring or the holder owns it now. When the fill ring was full, the frame goes back to the pool.
 * The batch released, the ring topped up.
 */
std::size_t Socket::poll(std::size_t max, backends::FrameSink &sink) {
  if (m_tx_kick_pending) {
    complete_tx();  // a refused wake-up: ask again now (\see m_tx_kick_pending)
  }

  // The RX ring is drained in a batch, not one descriptor per call. One at a time, the kernel consumes fill-ring
  // frames faster than the socket returns them under a high receive rate. On kernel 6.8 with mlx5 that drains the
  // fill ring and trips a NULL dereference in the driver's mlx5e_post_rx_wqes; 6.17 drops the frames. The fill ring
  // is topped up after the batch (\see replenish_fill_ring).
  //
  // Every descriptor peeked is processed and released. The peek advances the ring's cached consumer index by the
  // full count, so a clamp after it would skip descriptors for good. The batch is therefore bounded by `max` before
  // the peek.
  std::uint32_t rx_index = 0;
  const std::uint32_t batch = static_cast<std::uint32_t>(std::min<std::size_t>(max, MAX_BATCH_SIZE));
  const std::uint32_t received = batch == 0 ? 0 : ::xsk_ring_cons__peek(&m_rx, batch, &rx_index);
  if (received == 0) {
    // Nothing received does not mean nothing to do: a ring the kernel drained (a burst dropped, then silence) is
    // refilled here and the kernel woken if it asked. When the ring is at its target this is one ring-level check.
    service_fill_ring();
    return 0;
  }

  // The direct repost: one fill-ring slot reserved per drained frame, all or nothing. A full fill ring falls back to
  // the shared pool below. A frame then costs what a plain one-for-one repost costs while the ring has room.
  std::uint32_t fill_index = 0;
  const std::uint32_t direct = xsk_ring_prod__reserve(m_fill_ring, received, &fill_index);

  std::size_t delivered = 0;
  for (std::uint32_t i = 0; i < received; i++) {
    const struct xdp_desc *descriptor = xsk_ring_cons__rx_desc(&m_rx, rx_index + i);
    const std::uint64_t address = xsk_umem__extract_addr(descriptor->addr);
    if (deliver_or_drop(address, descriptor->len, sink)) {
      ++delivered;
    }
    if (i < direct) {
      // The frame's own slot on the fill ring: the frame itself, or a fresh one when the sink sent or took it. The TX
      // ring owns a sent frame until its completion returns it to the pool: reposted here as well, the NIC could
      // overwrite an echo before it left.
      *xsk_ring_prod__fill_addr(m_fill_ring, fill_index + i) =
          (m_owner.m_rx_frame_sent || m_owner.m_rx_frame_taken) ? replacement_frame() : address;
    } else if (!m_owner.m_rx_frame_sent && !m_owner.m_rx_frame_taken) {
      // The fill ring was full: the frame goes back to the shared pool. The descriptor's address points past the RX
      // headroom, so it is masked back to the frame's base.
      m_umem.release_frame(Umem::frame_base(address));
    }
  }

  if (direct > 0) {
    ::xsk_ring_prod__submit(m_fill_ring, direct);
    wake_fill_ring_if_asked();
  }
  ::xsk_ring_cons__release(&m_rx, received);
  service_fill_ring();
  return delivered;
}

bool Socket::deliver_or_drop(std::uint64_t address, std::uint32_t length, backends::FrameSink &sink) {
  mem::ViewBuffer buffer = m_umem.buffer().slice(address, length);
  ++m_received;
  net::Packet<mem::ViewBuffer> packet = net::Packet<mem::ViewBuffer>::create<Headers>(buffer);

  const net::IpHeader &ip_header = packet.get_header<net::IpHeader, Headers>();
  const net::UdpHeader &udp_header = packet.get_header<net::UdpHeader, Headers>();

  // The sender is the frame header's position. The tuple of source IP and UDP source port stays the guard that the
  // frame comes from a peer. A frame from a foreign endpoint is dropped, this node's own looped-back broadcast
  // included, whose source is the local IP. So is one whose header names another position than its endpoint's. A
  // frame carries its sender's port as source, so the tuple names the peer process whatever port it bound.
  const net::IpAddress source_ip = ip_header.from();
  const std::uint16_t source_port = udp_header.source_port();

  // The frame in the callback, for `tx` and the repost decision of `poll`.
  m_owner.m_rx_frame_in_callback = Umem::frame_base(address);
  m_owner.m_rx_frame_sent = false;
  m_owner.m_rx_frame_taken = false;
  bool delivered = false;

  // A bootstrap straggler is dropped, never dispatched; so is anything that is not a frame. A straggler is a
  // duplicate discovery hello still in flight when its reply arrived, on the port the data plane shares with
  // discovery. Each backend keeps a switch of its own on `net::classify`. Here the bytes sit behind the transport
  // headers of a UMEM frame, and a shared helper would add a call per frame.
  const std::size_t payload_bytes = packet.size() > TRANSPORT_HEADERS ? packet.size() - TRANSPORT_HEADERS : 0;
  switch (net::classify(packet.data() + TRANSPORT_HEADERS, payload_bytes, m_cluster.size())) {
    case net::FrameKind::FRAME: {
      net::FrameHeader header;
      std::memcpy(&header, packet.data() + TRANSPORT_HEADERS, net::FrameHeader::size);

      // Delivered when the endpoint is a peer's and the header names that peer's position.
      const auto position = m_cluster.discovered_position(source_ip, source_port);
      if (position.has_value() && *position == header.sender()) {
        net::Packet<mem::ViewBuffer> frame_packet =
            net::Packet<mem::ViewBuffer>::create<Headers>(buffer.slice(0, Headers::size + header.length()));
        // The slot is the frame's index in the UMEM.
        net::Frame<> frame =
            m_owner.frame_for(header.sender(), frame_packet, Umem::frame_base(address) / Umem::DEFAULT_FRAME_SIZE);
        sink(frame);
        delivered = true;
        // The holder keeps the UMEM frame: the fill ring gets a replacement.
        m_owner.m_rx_frame_taken = m_owner.consumed(frame);
      } else {
        ++m_stats.foreign;
      }
      break;
    }
    case net::FrameKind::STRAGGLER: ++m_stats.stragglers; break;
    case net::FrameKind::FOREIGN: ++m_stats.foreign; break;
  }

  m_owner.m_rx_frame_in_callback = UINT64_MAX;
  return delivered;
}

void Socket::replenish_fill_ring() {
  // The fill ring is regulated to its target on top of the direct repost. Under saturation a standing backlog parks
  // most of the receive frames in the RX ring. The one-for-one repost alone then pins the posted level near the batch
  // size while the TX half of the pool idles. Thirty-two entries are about 20 us of burst tolerance at line rate, so
  // the NIC drops in hardware (rx_out_of_buffer) whenever the loop is late. Topping up from the free pool keeps the
  // posted level at the target minus the backlog, which is what `Options::afxdp_umem_frames` provisions. When the
  // ring is already at its target this is a single ring-level check.
  const std::uint32_t ring_size = m_umem.slot_count();
  const std::uint32_t target = m_fill_target;  // this socket's share of the receive half

  // The free pool is never drained below what `create_packet` needs for sends: an eighth of the frames.
  const std::uint32_t tx_floor = m_umem.slot_count() / 8;
  const std::uint32_t free_slots = xsk_prod_nb_free(m_fill_ring, ring_size);
  const std::uint32_t posted = ring_size - std::min(ring_size, free_slots);
  const std::uint32_t frames = m_umem.free_frames();
  const std::uint32_t available = frames > tx_floor ? frames - tx_floor : 0;
  const std::uint32_t wanted = posted < target ? std::min(target - posted, available) : 0;
  if (wanted == 0) {
    return;
  }

  std::uint32_t fill_index = 0;
  const std::uint32_t reserved = xsk_ring_prod__reserve(m_fill_ring, wanted, &fill_index);
  for (std::uint32_t i = 0; i < reserved; i++) {
    *xsk_ring_prod__fill_addr(m_fill_ring, fill_index + i) = m_umem.acquire_frame();
  }
  if (reserved > 0) {
    ::xsk_ring_prod__submit(m_fill_ring, reserved);
  }
}

void Socket::wake_fill_ring_if_asked() {
  if (xsk_ring_prod__needs_wakeup(m_fill_ring) == 0) {
    return;
  }
  // At most once per limiter window: a zero-copy kernel clears the flag in its NAPI, and a spinning loop's empty
  // polls would each send another wake-up until it ran.
  const auto now = std::chrono::steady_clock::now();
  if (now < m_rx_wakeup_at) {
    return;
  }
  rx_wakeup();
  m_rx_wakeup_at = now + KICK_RETRY_EVERY;
}

}  // namespace commpass::backends::afxdp
