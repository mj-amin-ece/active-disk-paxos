#pragma once

#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/queue_pair.h"
#include "system/system.h"

#include <cstdint>
#include <memory>

/*
 * The UC queue pair (layer 7, backends/rdma): an owning wrapper of an unreliable connected `ibv_qp`, the two-sided
 * data path's pair. One per peer, connected to the peer's pair after the bootstrap handshake. A send is posted to
 * that pair; the receives come through the shared receive queue of the context (`context/uc_context.h`).
 */

namespace commpass::backends::rdma {

/**
 * A queue pair for unreliable connected (UC) communication, owned: `create` or `create_with_srq` makes one, the
 * destructor destroys it. Movable, never copied. An empty pair (`get() == nullptr`) is what a default-constructed or
 * moved-from object holds; the context's table has one at this node's own position.
 */
class UCQueuePair {
 private:
  std::unique_ptr<ibv_qp, QueuePairDeleter> m_qp;

 public:
  UCQueuePair() noexcept = default;

  /** Take ownership of a pair the driver created. */
  explicit UCQueuePair(ibv_qp *owned) noexcept : m_qp(owned) {}

  /**
   * A new UC queue pair on `pd` with a receive queue of its own, in the RESET state.
   * \param pd The protection domain the pair belongs to.
   * \param send_cq The completion queue for send completions.
   * \param receive_cq The completion queue for receive completions.
   * \param send_wr The maximum number of outstanding send work requests.
   * \param receive_wr The maximum number of outstanding receive work requests.
   * \return The pair, which the caller owns.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses the pair.
   */
  [[nodiscard]] static UCQueuePair create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                          std::size_t send_wr, std::size_t receive_wr);

  /**
   * A new UC queue pair on `pd` that receives through the shared receive queue `srq`, in the RESET state.
   * \param pd The protection domain the pair belongs to.
   * \param send_cq The completion queue for send completions.
   * \param receive_cq The completion queue for receive completions.
   * \param send_wr The maximum number of outstanding send work requests.
   * \param srq The shared receive queue the pair's receives are posted on.
   * \return The pair, which the caller owns.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses the pair.
   */
  [[nodiscard]] static UCQueuePair create_with_srq(struct ibv_pd *pd, CompletionQueue &send_cq,
                                                   CompletionQueue &receive_cq, std::size_t send_wr,
                                                   struct ibv_srq *srq);

  /** The driver's pair, for the verbs that take it; null when empty. */
  [[nodiscard]] struct ibv_qp *get() noexcept { return m_qp.get(); }

  /** The driver's pair, read-only. */
  [[nodiscard]] const struct ibv_qp *get() const noexcept { return m_qp.get(); }

  /**
   * Take the pair from RESET to INIT.
   * \param port_num The local port the pair uses.
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when the transition fails.
   */
  UCQueuePair &init(std::size_t port_num);

  /**
   * Connect the queue pair to the queue pair of a remote system: RTR, then RTS.
   * \param remote The remote system to connect to.
   * \param remote_qpn The remote queue pair number.
   * \param port_num The local port number to use.
   * \param sgid_index The index of the source GID in the local port's GID table (ah_attr.grh.sgid_index). It selects
   *        RoCEv1 or RoCEv2 on a RoCE port; on InfiniBand it is the link-local index.
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when a transition fails.
   */
  UCQueuePair &connect(const system::RemoteSystem &remote, std::uint32_t remote_qpn, std::uint32_t port_num,
                       std::uint8_t sgid_index);

  /**
   * Post a send of `length` bytes at `address` on the pair (`ibv_post_send`).
   * \param address The address of the data to send (inside a registered region).
   * \param length The length of the data to send.
   * \param lkey The local key of the memory region.
   * \param id The work request identifier.
   * \param flags The flags to use.
   * \return false when the device refused the post: the frame is dropped and counted.
   * \see ibv_post_send
   */
  [[nodiscard]] bool post_send(std::uintptr_t address, std::size_t length, std::uint32_t lkey, WorkRequestID id,
                               int flags);

  /**
   * Post a receive into the `length` bytes at `address`, on the pair's own receive queue (`ibv_post_recv`).
   * \param address The address of the buffer to receive into (inside a registered region).
   * \param length The length of the data to receive.
   * \param lkey The local key of the memory region.
   * \param id The work request identifier.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see ibv_post_recv
   */
  void post_receive(std::uintptr_t address, std::size_t length, std::uint32_t lkey, WorkRequestID id);
};

}  // namespace commpass::backends::rdma
