#pragma once

#include "backends/rdma/completion_queue.h"
#include "backends/rdma/queue_pair/queue_pair.h"

#include <cstddef>
#include <cstdint>
#include <memory>

/*
 * The UD queue pair (layer 7, backends/rdma): an owning wrapper of an unreliable datagram `ibv_qp`. A datagram pair
 * needs no connection: it goes RESET, INIT, RTR, RTS once and then sends to any address handle and queue pair
 * number. That is how the multicast channel reaches the group (`multicast.h`) and how the dormant UD context would
 * reach each peer (`context/ud_context.h`).
 */

namespace commpass::backends::rdma {

/**
 * A queue pair for unreliable datagram (UD) communication, owned: `create` makes one, the destructor destroys it.
 * Movable, never copied; an empty pair (`get() == nullptr`) is what a default-constructed or moved-from object holds.
 */
class UDQueuePair {
 private:
  std::unique_ptr<ibv_qp, QueuePairDeleter> m_qp;

 public:
  UDQueuePair() noexcept = default;

  /** Take ownership of a pair the driver created. */
  explicit UDQueuePair(ibv_qp *owned) noexcept : m_qp(owned) {}

  /**
   * A new UD queue pair on `pd`, in the RESET state.
   * \param pd The protection domain the pair belongs to.
   * \param send_cq The completion queue for send completions.
   * \param receive_cq The completion queue for receive completions.
   * \param send_wr The maximum number of outstanding send work requests.
   * \param receive_wr The maximum number of outstanding receive work requests.
   * \return The pair, which the caller owns.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses the pair.
   */
  [[nodiscard]] static UDQueuePair create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                          std::size_t send_wr, std::size_t receive_wr);

  /** The driver's pair, for the verbs that take it; null when empty. */
  [[nodiscard]] struct ibv_qp *get() noexcept { return m_qp.get(); }

  /** The driver's pair, read-only. */
  [[nodiscard]] const struct ibv_qp *get() const noexcept { return m_qp.get(); }

  /**
   * Take the pair from RESET to INIT, with the library's Q_Key (`QKEY`).
   * \param port_num The local port the pair uses.
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when the transition fails.
   */
  UDQueuePair &init(std::size_t port_num);

  /**
   * Take the pair to RTR (ready to receive).
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when the transition fails.
   */
  UDQueuePair &rtr();

  /**
   * Take the pair to RTS (ready to send).
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when the transition fails.
   */
  UDQueuePair &rts();

  /**
   * Post a send of `length` bytes at `pointer` to the pair `remote_qpn` behind `address_handle` (`ibv_post_send`).
   * \param pointer The pointer to the data to send.
   * \param length The length of the data to send.
   * \param lkey The local key of the memory region.
   * \param wrid The work request identifier.
   * \param flags The flags for the send operation.
   * \param address_handle The address handle of the destination (a peer's, or the multicast group's).
   * \param remote_qpn The remote queue pair number.
   * \return false when the device refused the post: the caller drops the frame; nothing is thrown.
   * \see ibv_post_send
   */
  [[nodiscard]] bool post_send(std::uintptr_t pointer, std::size_t length, std::uint32_t lkey, std::uint64_t wrid,
                               int flags, struct ibv_ah *address_handle, int remote_qpn);

  /**
   * Post a receive into the `length` bytes at `pointer` (`ibv_post_recv`).
   * \param pointer The pointer to the data to receive.
   * \param length The length of the data to receive.
   * \param lkey The local key of the memory region.
   * \param wrid The work request identifier.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see ibv_post_recv
   */
  void post_receive(std::uintptr_t pointer, std::size_t length, std::uint32_t lkey, std::uint64_t wrid);
};

}  // namespace commpass::backends::rdma
