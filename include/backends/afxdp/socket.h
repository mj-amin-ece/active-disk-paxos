#pragma once

#include "backends/backend.h"
#include "net/frame.h"
#include "net/frame_filter.h"
#include "net/header/ethernet_header.h"
#include "net/header/ip_header.h"
#include "net/header/udp_header.h"
#include "net/packet.h"
#include "rings.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"
#include "system/system.h"
#include "umem.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <linux/if_xdp.h>
#include <memory>

/*
 * The AF_XDP socket (layer 7, backends): one XSK bound to the interface's queue over the UMEM, with its RX and TX
 * rings. `tx` puts a UMEM frame on the TX ring and wakes the kernel when the ring asks for it (a refused wake-up is
 * retried, never waited for). `poll` drains a batch of the RX ring, hands each frame of the cluster to the loop's
 * sink and gives the frames back to the fill ring. `backend.h` owns one socket per queue of its set and forms the
 * frames the first one sends.
 */

namespace test_support {
struct AfxdpAccess;
}  // namespace test_support

namespace commpass::backends::afxdp {

class Backend;

/**
 * One AF_XDP socket: an XSK bound to one RX queue of the interface, over the backend's UMEM. It sends frames of the
 * UMEM through its TX ring and delivers the frames the kernel's redirect put on its RX ring.
 */
class Socket {
 public:
  /** Whose fill and completion rings a socket of the set uses: the UMEM's own (the first socket) or rings of its own.
   */
  enum class Rings : std::uint8_t { UMEM, OWN };

  friend struct ::test_support::AfxdpAccess;  // the transmit ring, for the test of the refusal path
                                              // (tests/support/afxdp_access.h)
 private:
  using raw_destructor = decltype(&::xsk_socket__delete);
  using Headers = net::HeadersTuple<net::EthernetHeader, net::IpHeader, net::UdpHeader, net::FrameHeader>;

  /** The transport headers (Ethernet, IP, UDP): where the frame header starts in a received frame. */
  static constexpr std::size_t TRANSPORT_HEADERS = Headers::size - net::FrameHeader::size;

  /** The most descriptors one `poll` peeks (the loop asks for 8): the batch the fill ring is replenished after. */
  static constexpr std::uint32_t MAX_BATCH_SIZE = 32;
  static constexpr int XDP_FLAGS = 0;
  // XDP_USE_NEED_WAKEUP lets the kernel set XDP_RING_NEED_WAKEUP on the TX and fill rings, so user space skips the
  // `sendto` wake-up while the kernel is already draining. Without the flag the wake-up would be unconditional. No
  // copy mode is forced: the kernel binds zero-copy where the driver supports it.
  static constexpr int BIND_FLAGS = XDP_USE_NEED_WAKEUP;

  /** The completions `wait_for_free_frame` reaps before it gives the pool up for lost (`capacity`): a bound, not a
   * time. */
  static constexpr std::uint64_t FRAME_WAIT_SPINS = 100'000'000;

  /**
   * The errnos a refused TX wake-up comes back with: the queue busy, a buffer short, the link in a flap. The frames
   * stay in the ring (EBUSY: the device dropped them) and the kick is retried; any other errno is the socket gone.
   */
  static constexpr std::array KICK_REFUSALS = {ENOBUFS, EAGAIN, EBUSY, ENETDOWN};

  /** The errnos a fill ring wake-up comes back with when the kernel has nothing to receive: not failures. */
  static constexpr std::array<int, 5> RX_WAKEUP_REFUSALS{EAGAIN, EWOULDBLOCK, EINTR, ENOBUFS, EBUSY};

  /** The cluster: the sender of a received frame is looked up by its endpoint, and the frame's sender checked against
   * it. */
  const system::Cluster &m_cluster;

  /** The interface the socket is bound to. */
  const system::NetworkInterface &m_interface;

  /** The RX ring: the frames the kernel's redirect delivered (a consumer ring, the kernel fills it). */
  RingCons m_rx{};

  /** The TX ring: the frames to send (a producer ring, `tx` fills it). */
  RingProd m_tx{};

  /** The UMEM the rings' frames live in (shared with the backend, which builds the packets in it). */
  Umem &m_umem;

  /** The owning backend's drop counters (bootstrap stragglers, foreign frames). */
  backends::Backend::Stats &m_stats;

  /** The backend this socket delivers for: the owner of every frame it hands the sink. */
  Backend &m_owner;

  /** The RX queue this socket is bound to and registered under in the instance's XSK map. */
  unsigned m_queue;

  /**
   * The fill and completion rings this socket drives: the UMEM's for the first socket of the set (the one that
   * sends), its own for the others. The own rings are created with the socket by `xsk_socket__create_shared`: one
   * UMEM, one socket per queue.
   */
  RingProd m_own_fill_ring{};
  RingCons m_own_completion_ring{};
  RingProd *m_fill_ring;
  RingCons *m_completion_ring;

  /** The frames this socket keeps posted on its fill ring: the receive half of the UMEM divided among the set's
   * sockets. */
  std::uint32_t m_fill_target;

  /** The frames this socket's polls took off its RX ring, delivered or dropped: the count per queue. */
  std::uint64_t m_received{0};

  /** The libxdp socket handle. */
  std::unique_ptr<struct xsk_socket, raw_destructor> m_socket;

  /**
   * The last TX wake-up was refused: `sendto` came back with `EAGAIN`, `EBUSY`, `ENOBUFS` or `ENETDOWN` (the queue
   * busy, a buffer short, the link in a flap). The submitted descriptors sit in the ring until the kernel is asked
   * again. A program whose next send waits for a reply to those very frames would otherwise wait for ever. The kick
   * is retried at the next poll and before the loop blocks (\see kick, tx_kick_pending).
   */
  bool m_tx_kick_pending{false};

  /** When a refused kick may be retried: a dead link must not become a syscall storm. */
  std::chrono::steady_clock::time_point m_kick_retry_at;

  /** The first refusal of the streak in progress, and whether the streak's WARNING has been logged. */
  std::chrono::steady_clock::time_point m_kick_refused_since;
  bool m_kick_streak_warned{false};

  /** In a refusal streak: the last kick took nothing and nothing completed during it (cleared by a success or a batch
   * taken). */
  bool m_kick_refused{false};

  /** When the fill ring's wake-up may be sent again. */
  std::chrono::steady_clock::time_point m_rx_wakeup_at;

  /** The errno of the last refused wake-up, which the statistics line prints. */
  int m_last_kick_errno{0};

  /** A refused kick is retried at most this often; the loop keeps polling in between, without a syscall. A link down
   * for good then costs a spinning core, not a syscall storm. */
  static constexpr auto KICK_RETRY_EVERY = std::chrono::microseconds(100);

  /** A streak of refusals this long is logged once at WARNING. The frames are waiting and the loop is spinning; without
   * the line, only the counter at the exit would tell. */
  static constexpr auto KICK_REFUSED_WARN_AFTER = std::chrono::seconds(1);

  /**
   * Send the fill ring's wake-up: a zero-length `recvfrom` when the kernel asked for one after a refill. The kernel
   * stopped receiving for want of frames and waits to be told the ring holds some again. `EAGAIN`, `EWOULDBLOCK`,
   * `EINTR`, `ENOBUFS` and `EBUSY` are the kernel's "nothing to receive" and count as a wake-up sent; any other errno
   * is the socket gone.
   * \throws `EnvironmentError` (`socket-io`) when `recvfrom` fails with any other errno.
   */
  void rx_wakeup();

  /** Kick the kernel when the fill ring's flag asks for it (after every submit, and after an empty poll's refill). */
  void wake_fill_ring_if_asked();

  /** Send the TX wake-up: `sendto` when the ring asks for one or the last one was refused; a refusal is counted.
   * \throws `EnvironmentError` (`socket-io`) when `sendto` fails with an errno that is not a refusal. */
  void kick();

  /** Take a fresh frame for a fill-ring slot whose own frame was sent or taken; the completions are drained first when
   * the pool is empty. */
  std::uint64_t replacement_frame();

  /**
   * One received frame, `length` bytes at UMEM offset `address`: parsed, classified, and handed to `sink` when it is
   * a frame of this cluster whose header names its endpoint's position. A bootstrap straggler or anything foreign is
   * counted and dropped. Sets the backend's taken flag for the caller's repost decision; `tx` sets the sent flag.
   * \return whether it was delivered.
   */
  bool deliver_or_drop(std::uint64_t address, std::uint32_t length, backends::FrameSink &sink);

  /**
   * Top the fill ring up to its target from the free pool after a batch's direct repost; the target is this socket's
   * share of the receive half. Under a standing backlog the direct repost alone pins the posted level near the batch
   * size and the NIC drops in hardware. The pool is never drained below the frames `create_packet` needs for sends.
   */
  void replenish_fill_ring();

 public:
  /**
   * Opens an AF_XDP socket on queue `if_queue` of `interface` and enters it in the redirect map under that queue.
   * Its share of the receive frames is posted on its fill ring.
   * \param cluster the cluster: the endpoints a received frame is checked against
   * \param interface the network interface used by the socket
   * \param if_queue the index of the queue in the network interface
   * \param bpf_map_fd the file descriptor of the XSK map the redirect program steers into
   * \param umem the Umem used by the socket
   * \param stats the backend's drop counters, which the receive path updates
   * \param owner the backend: the owner of the frames handed to the sink
   * \param rings `Rings::UMEM` for the first socket of the set: it drives the UMEM's own fill and completion rings
   *        and sends. `Rings::OWN` for another socket of the set, which creates rings of its own.
   * \param fill_target the frames this socket keeps posted on its fill ring
   * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses the socket, the map entry or the broadcast
   * option.
   */
  Socket(system::Cluster &cluster, const system::NetworkInterface &interface, std::uint32_t if_queue, int bpf_map_fd,
         Umem &umem, backends::Backend::Stats &stats, Backend &owner, Rings rings, std::uint32_t fill_target);

  /**
   * Send the TX wake-up when the ring asks for one (or the last one was refused), then reap the completion ring: the
   * frames sent go back to the pool.
   */
  void complete_tx();

  /** The RX queue this socket is bound to. */
  [[nodiscard]] unsigned queue() const noexcept { return m_queue; }

  /** The frames this socket's polls took off its RX ring, delivered or dropped. */
  [[nodiscard]] std::uint64_t received() const noexcept { return m_received; }

  /** The fill ring this socket drives (the UMEM's for the first socket, its own for another). */
  [[nodiscard]] RingProd &fill_ring() noexcept { return *m_fill_ring; }

  /** The kernel's counters for this socket (`getsockopt XDP_STATISTICS`): frames dropped and the rings found empty.
   * \throws `EnvironmentError` (`socket-io`) when `getsockopt` fails. */
  [[nodiscard]] xdp_statistics statistics() const;

  /** Logs the kernel's statistics once. The level is WARNING when the kernel dropped frames or found the fill ring
   * empty, which is what a lost reply looks like from the receiver, and DEBUG otherwise. */
  ~Socket();

  /** The socket's file descriptor, which the socket keeps owning: the backend's readiness, alone or in an epoll set. */
  [[nodiscard]] int fd() const noexcept { return ::xsk_socket__fd(m_socket.get()); }

  /** Whether a refused TX wake-up is waiting for its retry (\see m_tx_kick_pending); the backend's arm_readiness
   * retries it before the loop blocks. */
  [[nodiscard]] bool tx_kick_pending() const noexcept { return m_tx_kick_pending; }

  /** Top the fill ring up to its target and kick the kernel if its flag asks: on an empty poll and before the loop
   * blocks. */
  void service_fill_ring() {
    replenish_fill_ring();
    wake_fill_ring_if_asked();
  }

  /** Retry a refused TX wake-up now (the backend, before the loop blocks) and reap the completions. */
  void retry_tx_kick() { complete_tx(); }

  /**
   * Deliver up to `min(max, MAX_BATCH_SIZE)` received frames to `sink` without blocking, each a reference into the
   * UMEM that is valid until the sink returns (no copy). One peek of the RX ring; every descriptor peeked is processed
   * and released, and the drained frames go back to the fill ring. \return how many frames were delivered.
   */
  std::size_t poll(std::size_t max, backends::FrameSink &sink);

  /**
   * Transmit a frame of this socket's UMEM, without a copy: the buffer must contain the entire packet to be
   * sent, including the Ethernet, IP and UDP headers.
   * \param buffer the frame to send (a slice of a UMEM frame the backend's `create_packet` handed out)
   * \return false when the transmit ring is full after one completion pass. The frame goes back to the pool, unless
   *         it is the receive frame of the callback in progress, which the receive path reposts; the caller counts
   *         the drop.
   * \throws `LogicError` (`foreign-buffer`) when the buffer is not a frame of this socket's UMEM.
   */
  bool tx(mem::ViewBuffer buffer);

  /**
   * Backpressure for frame acquisition: reap send completions (waking the kernel when the TX ring requests it) until
   * the UMEM has a free frame again. The shared pool can transiently empty when completions lag the send rate, and
   * acquiring would otherwise fail. At millions of sends per second a sub-millisecond completion lag is enough.
   * \throws `ConfigError` (`capacity`) when no frame returns within `FRAME_WAIT_SPINS` completion passes (a leak).
   */
  void wait_for_free_frame();
};

}  // namespace commpass::backends::afxdp
