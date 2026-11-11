#pragma once

#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/uc_queue_pair.h"
#include "mem/buffer.h"

#include <cstdint>

/*
 * The UC context (layer 7, backends/rdma): the two-sided data path. One unreliable connected queue pair per peer,
 * every receive on one shared receive queue, the peers' pairs connected after the UC handshake round. The round
 * also carries each peer's landing area (its key and address) for the one-sided writes. The backend owns one and
 * posts its sends and receives through it; the read channel shares its device resources.
 */

namespace test_support {
struct RdmaAccess;
}  // namespace test_support

namespace commpass::backends::rdma {

/** The context of the UC (unreliable connected) transport: one queue pair per peer on a shared receive queue. */
class UCContext : public BaseContext {
  friend struct ::test_support::RdmaAccess;  // a pair's state, for the tests of the refusal path
                                             // (tests/support/rdma_access.h)
 private:
  /**
   * The shared receive queue: every receive is posted on it once, whichever peer's pair the frame arrives on.
   *
   * Declared before the queue pairs that use it, since members are destroyed in reverse order. Verbs refuses to
   * destroy a shared receive queue while a pair still refers to it (EBUSY). After that the protection domain cannot
   * be deallocated either, and both leak at every teardown.
   */
  std::unique_ptr<struct ibv_srq, decltype(&ibv_destroy_srq)> m_srq{nullptr, &ibv_destroy_srq};

  /**
   * One queue pair per remote, indexed by the peer's position like every other per-peer table here; sized by the
   * cluster, self's slot an empty pair.
   */
  std::vector<UCQueuePair> m_queue_pairs;

  /** The peer's position at each local queue pair number: a completion carries the number, and the position is the
   * frame's sender. */
  std::unordered_map<std::uint32_t, std::size_t> m_local_qpn_to_remote_pos;

  /** Each peer's landing key, which a one-sided write to it carries. Indexed by the peer's position. \see
   * m_queue_pairs */
  std::vector<std::uint32_t> m_rkeys;

  /** Where each peer's landing area starts, the base of a one-sided write's address. Indexed by the peer's position.
   * \see m_queue_pairs */
  std::vector<std::uintptr_t> m_remote_passive_buffer_start;

  void post_receive(const mem::ViewBuffer &buffer, WorkRequestID id) override;
  bool post_send(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) override;

 public:
  /** The headers of a UC frame: the frame header alone. */
  using Headers = net::HeadersTuple<net::FrameHeader>;

  /**
   * The base context, then the shared receive queue, then one pair per peer in INIT. The UC handshake round carries
   * each pair's number and the landing key and address of this node; every pair is connected on the reply of its
   * peer. Last, the receive area is posted but for the multicast channel's slots.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses a resource.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses a receive post. Whatever the exchange throws
   *         propagates.
   */
  UCContext(const system::Cluster &cluster, const system::NetworkInterface &interface, mem::BufferedArena &arena,
            std::optional<unsigned> completion_vector = std::nullopt);

  std::optional<Received> received(const ibv_wc &completion, mem::ViewBuffer &&buffer) override;

  /**
   * Post a one-sided RDMA WRITE of `buffer` into a peer's landing area.
   * \param peer The position of the peer whose landing area is written.
   * \param remote_address The address of the peer's slot.
   * \param remote_rkey The remote key of the peer's landing area.
   * \param buffer The bytes to write, inside a SEND slot.
   * \param slot The SEND slot the bytes sit in. The work request id names it, so the send queue's drain releases it
   *             on completion.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_write(net::Position peer, std::uintptr_t remote_address, std::uint32_t remote_rkey,
                  const mem::ViewBuffer &buffer, std::size_t slot);

  /**
   * Where slot `slot` of a peer's landing area lives, as the peer advertised it in the UC handshake.
   * \param peer The peer's position.
   * \param slot The index of the slot in the peer's landing area.
   * \return The peer's landing key and the slot's address.
   */
  std::pair<std::uint32_t, std::uintptr_t> remote_passive_info(net::Position peer, std::size_t slot) const;

  /** The number of this node's queue pair to `peer` (what its completions carry in `wc.qp_num`). */
  [[nodiscard]] std::uint32_t qpn_of(net::Position peer) const { return m_queue_pairs[peer.index()].get()->qp_num; }

  /** The peer behind a local queue pair number, or nothing for a number no pair of this context has (the group pair's,
   * a stranger's). */
  [[nodiscard]] std::optional<net::Position> position_of_qpn(std::uint32_t local_qpn) const {
    const auto found = m_local_qpn_to_remote_pos.find(local_qpn);
    return found == m_local_qpn_to_remote_pos.end()
        ? std::nullopt
        : std::optional<net::Position>{net::Position{static_cast<std::uint16_t>(found->second)}};
  }
};

}  // namespace commpass::backends::rdma
