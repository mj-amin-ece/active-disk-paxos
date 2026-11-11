#pragma once

#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/queue_pair.h"
#include "system/system.h"

#include <cstdint>
#include <memory>

/*
 * The RC queue pair (layer 7, backends/rdma): an owning wrapper of a reliable connected `ibv_qp`, the one-sided
 * plane's pair. RC is the one transport that carries READ and the atomics (the responder acknowledges and returns
 * data). So the read channel keeps one small RC pair per peer and one looped back to this node (`read_channel.h`);
 * the two-sided data path stays on UC.
 */

namespace commpass::backends::rdma {

/**
 * A queue pair for reliable connected (RC) communication, owned: `create` makes one, the destructor destroys it.
 * Movable, never copied. An empty pair (`get() == nullptr`) is what a default-constructed or moved-from object holds;
 * the read channel's table has one at this node's own position.
 */
class RCQueuePair {
 private:
  std::unique_ptr<ibv_qp, QueuePairDeleter> m_qp;

 public:
  RCQueuePair() noexcept = default;

  /** Take ownership of a pair the driver created. */
  explicit RCQueuePair(ibv_qp *owned) noexcept : m_qp(owned) {}

  /**
   * The fail-fast requester knobs, the default for a pair pointing at a remote peer. The pair serves pull-style reads
   * where the caller blocks on each completion, so a read to a dead peer must error out in about 2 ms. The
   * conventional retries of about half a second would hold the caller for their length. A monitor frozen in retries
   * stops its own heartbeats and is falsely suspected in turn. A read that was lost is retried at the caller's next
   * check interval.
   */
  static constexpr std::uint8_t FAILFAST_TIMEOUT = 8;  // 4.096 us * 2^8 ~= 1 ms per attempt
  static constexpr std::uint8_t FAILFAST_RETRY_COUNT = 1;
  static constexpr std::uint8_t FAILFAST_RNR_RETRY = 1;

  /**
   * The patient requester knobs, for a pair whose destination cannot be dead: the loopback pair. Erroring out there
   * costs the node its own replica for good, since an RC queue pair that hits its retry limit goes to ERROR and there
   * is no reset path. So the loopback pair rides out transient stalls (a descheduled thread, a busy port) instead.
   */
  static constexpr std::uint8_t PATIENT_TIMEOUT = 14;  // 4.096 us * 2^14 ~= 67 ms per attempt
  static constexpr std::uint8_t PATIENT_RETRY_COUNT = 7;
  // For rnr_retry, 7 is the value InfiniBand reserves for "retry forever", not seven attempts. It is inert on this
  // channel either way: RNR NAKs arise only when a receive work request is missing, and READ, the atomics and WRITE
  // consume none. Set for consistency with the patient retry policy.
  static constexpr std::uint8_t PATIENT_RNR_RETRY = 7;

  /** A requester retry policy: the three RTS retry knobs (\see FAILFAST_TIMEOUT, PATIENT_TIMEOUT). */
  struct RetryPolicy {
    std::uint8_t timeout;
    std::uint8_t retry_cnt;
    std::uint8_t rnr_retry;
    bool operator==(const RetryPolicy &) const = default;
  };

  /** The fail-fast retry policy: a peer that may be dead errors out in ~2 ms (the per-peer pairs on hardware). */
  static constexpr RetryPolicy FAIL_FAST{FAILFAST_TIMEOUT, FAILFAST_RETRY_COUNT, FAILFAST_RNR_RETRY};

  /** The patient retry policy: a destination that cannot meaningfully be dead rides out any stall (the loopback pair).
   */
  static constexpr RetryPolicy PATIENT{PATIENT_TIMEOUT, PATIENT_RETRY_COUNT, PATIENT_RNR_RETRY};

  /** The retry count the InfiniBand specification reserves as "forever" for RNR retries, and which soft-RoCE honours
   * for transport retries too. */
  static constexpr std::uint8_t INFINITE_RETRIES = 7;

  /** The software peer's transport retries: seven attempts of ~67 ms, so a dead peer errors out within half a second.
   */
  static constexpr std::uint8_t SOFTWARE_PEER_RETRY_COUNT = 6;

  /**
   * The retry policy of a pair towards a peer over a software RDMA device (soft-RoCE, soft-iWARP). The attempt is
   * long enough to outlast the responder's millisecond stalls after a heavy load, which the fail-fast budget reads as
   * a dead peer. A live replica would be marked unreachable for the run. The retry count is finite, since soft-RoCE
   * retries forever on 7 and a peer over it would never be found dead. \see PATIENT, the loopback pair's, whose
   * destination cannot die.
   */
  static constexpr RetryPolicy SOFTWARE_PEER{PATIENT_TIMEOUT, SOFTWARE_PEER_RETRY_COUNT, SOFTWARE_PEER_RETRY_COUNT};

  /**
   * The per-peer pairs' retry policy by the device: `SOFTWARE_PEER` on a software RDMA device, `FAIL_FAST` on
   * hardware, where a peer really can be dead and the caller blocks.
   */
  [[nodiscard]] static constexpr RetryPolicy retry_policy_for(bool software_device) noexcept {
    return software_device ? SOFTWARE_PEER : FAIL_FAST;
  }

  /**
   * The responder's RNR NAK timer, as the specification encodes it (`ibv_qp_attr::min_rnr_timer`, a 5-bit code).
   * Code 12 is 0.64 ms, the conventional minimum a requester is told to wait before it retries after a
   * receiver-not-ready NAK. Inert on this channel (nothing here consumes a receive), set for a well-formed RTR.
   */
  static constexpr std::uint8_t MIN_RNR_TIMER_CODE = 12;

  /** The one-sided depth of a pair, each side bounded by the device limit that governs it (\see one_sided_depths). */
  struct Depths {
    std::uint8_t responder;  ///< `max_dest_rd_atomic` (RTR): what this pair may serve
    std::uint8_t requester;  ///< `max_rd_atomic` (RTS): what this pair may initiate
  };

  /**
   * The depths to connect a pair with: `wanted` on both sides, bounded by the device's limits on the side each
   * governs (`ibv_query_device(3)`). `max_qp_rd_atom` is the responder's bound (what a pair may serve),
   * `max_qp_init_rd_atom` the requester's (what it may initiate). A limit reported as 0 does not bound.
   */
  [[nodiscard]] static constexpr Depths
  one_sided_depths(std::uint32_t max_qp_rd_atom, std::uint32_t max_qp_init_rd_atom, std::uint8_t wanted) noexcept {
    Depths depths{wanted, wanted};
    if (max_qp_rd_atom > 0 && max_qp_rd_atom < wanted) {
      depths.responder = static_cast<std::uint8_t>(max_qp_rd_atom);
    }
    if (max_qp_init_rd_atom > 0 && max_qp_init_rd_atom < wanted) {
      depths.requester = static_cast<std::uint8_t>(max_qp_init_rd_atom);
    }
    return depths;
  }

  /**
   * A new RC queue pair on `pd`, in the RESET state.
   * \param pd The protection domain the pair belongs to.
   * \param send_cq The completion queue of the send side: the one-sided posts complete here.
   * \param receive_cq The completion queue for receive completions (the read channel posts no receive, but verbs
   *        requires one).
   * \param send_wr The maximum number of outstanding send-side work requests.
   * \param receive_wr The maximum number of outstanding receive work requests.
   * \return The pair, which the caller owns.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses the pair.
   */
  [[nodiscard]] static RCQueuePair create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                          std::size_t send_wr, std::size_t receive_wr);

  /** The driver's pair, for the verbs that take it; null when empty. */
  [[nodiscard]] struct ibv_qp *get() noexcept { return m_qp.get(); }

  /** The driver's pair, read-only. */
  [[nodiscard]] const struct ibv_qp *get() const noexcept { return m_qp.get(); }

  /**
   * Take the pair from RESET to INIT, granting the paired remote READ and WRITE access through it: the responder
   * side of the one-sided operations.
   * \param port_num The local port the pair uses.
   * \param remote_atomic Whether to also grant IBV_ACCESS_REMOTE_ATOMIC, which lets the paired remote run atomics
   *        through this pair. Pass the context's `atomic_capable()`: a device that cannot serve atomics must not
   *        offer a responder that accepts them.
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when the transition fails.
   */
  RCQueuePair &init(std::size_t port_num, bool remote_atomic = false);

  /**
   * Connect to the remote queue pair: RTR then RTS, with the RC-specific reliability attributes (retry counts,
   * timeouts) and the one-sided depth both ways. The depth is `BaseContext::ATOMIC_SLOTS_PER_TARGET` outstanding
   * operations (the landing ring's slots per target), bounded by the device's limits.
   * \param remote The remote system this queue pair is paired with.
   * \param remote_qpn The remote queue pair number.
   * \param port_num The local outbound port.
   * \param sgid_index The local source GID table index.
   * \param retry_policy The requester's retry knobs: fail-fast by default, the software peer's on a software device
   *        (\see retry_policy_for).
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when a transition fails.
   */
  RCQueuePair &connect(const system::RemoteSystem &remote, std::uint32_t remote_qpn, std::uint32_t port_num,
                       std::uint8_t sgid_index, const RetryPolicy &retry_policy = FAIL_FAST);

  /**
   * Connect to a queue pair identified by raw addressing information, instead of by a RemoteSystem. This is the body
   * `connect` delegates to. It exists on its own for the loopback pair, the one a node uses to run one-sided
   * operations against its own atomic words. That pair has no RemoteSystem to read the destination out of: it targets
   * the local port's own LID and GID and its own queue pair number.
   * \param dlid The destination LID.
   * \param dgid16 The destination GID, as 16 raw bytes.
   * \param remote_qpn The destination queue pair number.
   * \param port_num The local outbound port.
   * \param sgid_index The local source GID table index.
   * \param timeout The RTS local ACK timeout exponent (`4.096 us * 2^timeout` per attempt). The default is the
   *        fail-fast value, for a peer that may be dead; the loopback pair takes the patient one (\see
   *        PATIENT_TIMEOUT).
   * \param retry_cnt The RTS transport retry count.
   * \param rnr_retry The RTS receiver-not-ready retry count.
   * \return A reference to this queue pair.
   * \throws `EnvironmentError` (`verbs-setup`) when a transition fails.
   */
  RCQueuePair &connect_raw(std::uint16_t dlid, const std::uint8_t *dgid16, std::uint32_t remote_qpn,
                           std::uint32_t port_num, std::uint8_t sgid_index, std::uint8_t timeout = FAILFAST_TIMEOUT,
                           std::uint8_t retry_cnt = FAILFAST_RETRY_COUNT, std::uint8_t rnr_retry = FAILFAST_RNR_RETRY);

  /**
   * Post a one-sided RDMA READ: fetch `length` bytes from the remote address into the local buffer. The completion
   * arrives on the send queue with the given id.
   * \param local_address The local destination buffer (inside a registered region).
   * \param length The number of bytes to read.
   * \param lkey The local key of the destination memory region.
   * \param remote_address The remote virtual address to read from.
   * \param rkey The remote key of the remote memory region.
   * \param id The work request identifier.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_read(std::uintptr_t local_address, std::size_t length, std::uint32_t lkey, std::uintptr_t remote_address,
                 std::uint32_t rkey, std::uint64_t id);

  /**
   * Post a one-sided RDMA compare-and-swap on a remote 64-bit word: if the word equals `compare`, replace it with
   * `swap`. Either way the value the responder found is written back into the 8-byte local buffer, so the caller
   * learns whether the swap happened by comparing it with `compare`. The completion arrives on the send queue with
   * the given id.
   * \param local_address The local 8-byte landing buffer for the value the responder found.
   * \param lkey The local key of the landing memory region.
   * \param remote_address The remote virtual address of the word; must be 8-byte aligned.
   * \param rkey The remote key of the remote memory region.
   * \param compare The value the remote word is expected to hold.
   * \param swap The value written when the comparison succeeds.
   * \param id The work request identifier.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_cas(std::uintptr_t local_address, std::uint32_t lkey, std::uintptr_t remote_address, std::uint32_t rkey,
                std::uint64_t compare, std::uint64_t swap, std::uint64_t id);

  /**
   * Post a one-sided RDMA WRITE: push `length` bytes from the local buffer into the remote address. The remote CPU is
   * not involved and the remote side is not notified. The completion arrives on the send queue with the given id.
   * \param local_address The local source buffer; must live inside a registered region.
   * \param length The number of bytes to write.
   * \param lkey The local key of the source memory region.
   * \param remote_address The remote virtual address to write to.
   * \param rkey The remote key of the remote memory region.
   * \param id The work request identifier.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_write(std::uintptr_t local_address, std::size_t length, std::uint32_t lkey, std::uintptr_t remote_address,
                  std::uint32_t rkey, std::uint64_t id);
};

}  // namespace commpass::backends::rdma
