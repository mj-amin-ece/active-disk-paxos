#pragma once

// Test-only access to the AF_XDP backend (a friend of afxdp::Backend and afxdp::Socket). The transmit ring can be
// filled without a submit, so a send meets the ring full and the refusal path is pinned.
#include "backends/afxdp/backend.h"
#include "backends/afxdp/socket.h"
#include "backends/afxdp/umem.h"

#include <chrono>
#include <cstdint>
#include <linux/if_xdp.h>
#include <xdp/xsk.h>

namespace test_support {

struct AfxdpAccess {
  using Backend = commpass::backends::afxdp::Backend;

  /** Reserve every descriptor of the transmit ring without submitting: the next tx() finds it full. */
  static std::uint32_t fill_tx_ring(Backend &backend) {
    std::uint32_t index = 0;
    std::uint32_t taken = 0;
    while (xsk_ring_prod__reserve(&backend.m_sockets.front()->m_tx, 1, &index) == 1) {
      ++taken;
    }
    return taken;
  }

  static std::uint32_t free_frames(Backend &backend) { return backend.m_umem.free_frames(); }

  /** Whether a fill-ring entry the kernel has not consumed yet names UMEM frame `slot`: the frame's index, the
   * `slot()` of a Frame or a Held. */
  static bool fill_ring_holds(Backend &backend, std::uint64_t slot) {
    const std::uint64_t base = slot * commpass::backends::afxdp::Umem::DEFAULT_FRAME_SIZE;

    for (const auto &socket : backend.m_sockets) {
      auto &ring = socket->fill_ring();
      for (std::uint32_t index = *ring.consumer; index != *ring.producer; ++index) {
        if (commpass::backends::afxdp::Umem::frame_base(*xsk_ring_prod__fill_addr(&ring, index)) == base) {
          return true;
        }
      }
    }
    return false;
  }

  /** The sockets of the set, one per queue. */
  static std::size_t sockets(Backend &backend) { return backend.m_sockets.size(); }

  /** The queue the `i`-th socket is bound to. */
  static unsigned queue_of(Backend &backend, std::size_t i) { return backend.m_sockets.at(i)->queue(); }

  /** The frames the `i`-th socket took off its RX ring (delivered or dropped). */
  static std::uint64_t received_on(Backend &backend, std::size_t i) { return backend.m_sockets.at(i)->received(); }

  /** Mark the last TX wake-up as refused, as the kernel's EAGAIN would; the next poll or arm_readiness must retry
   * and clear it. */
  static void mark_tx_kick_refused(Backend &backend) { backend.m_sockets.front()->m_tx_kick_pending = true; }

  static bool tx_kick_pending(Backend &backend) { return backend.m_sockets.front()->m_tx_kick_pending; }

  /** Hold the next retry off for `delay` (the limiter), or make it due now. */
  static void set_tx_kick_retry_in(Backend &backend, std::chrono::nanoseconds delay) {
    backend.m_sockets.front()->m_kick_retry_at = std::chrono::steady_clock::now() + delay;
  }

  /** Raise the fill ring's need-wakeup flag as the kernel does when it drained the ring (the flags word is in the
   * shared mapping). The next refill must kick. */
  static void raise_fill_wakeup_flag(Backend &backend) {
    *backend.m_sockets.front()->fill_ring().flags |= XDP_RING_NEED_WAKEUP;
  }

  /** Hold the TX wake-up off (as a refusal a moment ago would), so the frames sent next wait in the ring. */
  static void hold_tx_kick(Backend &backend) {
    backend.m_sockets.front()->m_tx_kick_pending = true;
    backend.m_sockets.front()->m_kick_retry_at = std::chrono::steady_clock::now() + std::chrono::hours(1);
  }

  /** The kernel's counters for the socket (XDP_STATISTICS), for a test's diagnosis. */
  static xdp_statistics statistics(Backend &backend) { return backend.m_sockets.front()->statistics(); }

  /** The errno of the last refused TX wake-up (0 when none was refused). */
  static int last_kick_errno(Backend &backend) { return backend.m_sockets.front()->m_last_kick_errno; }

  /** The frames the kernel finished with so far (the completion ring's producer index, monotonic). */
  static std::uint32_t frames_completed(Backend &backend) {
    return __atomic_load_n(backend.m_umem.completion_ring().producer, __ATOMIC_ACQUIRE);
  }

  /** The frames the kernel has not taken off the TX ring yet (the producer's lead over the kernel's consumer). */
  static std::uint32_t tx_frames_waiting(Backend &backend) {
    return *backend.m_sockets.front()->m_tx.producer
        - __atomic_load_n(backend.m_sockets.front()->m_tx.consumer, __ATOMIC_ACQUIRE);
  }

  /** The fill ring's posted entries (its size less the free slots). */
  static std::uint32_t fill_ring_posted(Backend &backend) {
    return backend.m_umem.slot_count()
        - xsk_prod_nb_free(&backend.m_sockets.front()->fill_ring(), backend.m_umem.slot_count());
  }
};

}  // namespace test_support
