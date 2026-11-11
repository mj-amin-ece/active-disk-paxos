#pragma once

#include "backends/rdma/completion_queue.h"
#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/rc_queue_pair.h"
#include "mem/buffered_arena.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

/*
 * The read channel (layer 7, backends/rdma): the one-sided plane's transport. One reliable connected pair per peer
 * and one looped back to this node, connected in the read handshake round. The round also carries each node's atomic
 * word plane (its key, address and word count). The passive reads and the three atomic verbs post through it; the
 * backend owns one beside its UC context and shares the context's device, regions and send queue with it.
 */

namespace test_support {
struct RdmaAccess;  // tests/support/rdma_access.h
}  // namespace test_support

namespace commpass::backends::rdma {

/**
 * The one-sided channel: one RC (reliable connected) queue pair per remote. It pulls data out of a peer's landing
 * slots (`RemoteMemory::read`) and carries the atomic verbs: the READ, CAS and WRITE posts of the one-sided plane. RC
 * is required, since a one-sided READ and the atomics need a responder that returns data.
 *
 * The channel shares the context's protection domain, memory regions and send completion queue. READ completions
 * arrive there, tagged WorkRequestID::READ with the local destination slot as `queue_index`. Nothing is acquired or
 * released for them, since landing slots have no lifecycle. Queue pair numbers are exchanged over the cluster's
 * out-of-band channel in a second handshake round after the UC one. That round also carries the context's atomic word
 * plane (rkey, base address, word count).
 *
 * A pull-style failure detector uses the passive read: the monitored node only stores its heartbeat counter locally,
 * and the monitor reads it at each check interval.
 *
 * All per-peer state here is indexed by the peer's position, in `[0, cluster.size())`, with this node's slot empty.
 * `peer_position()` checks that a position has a pair in this channel. \see peer_position
 */
class ReadChannel {
  friend struct ::test_support::RdmaAccess;  // a raw verb over a pair, for the tests of the regions and the pairs'
                                             // attributes
 public:
  /**
   * Create one RC queue pair per remote and run the read handshake round, which connects each pair and records the
   * peer's atomic word plane.
   * \param context the context whose protection domain, completion queues and atomic word region this channel shares.
   * \param cluster the cluster whose remotes get a queue pair each.
   * \param interface the local interface, for the RDMA port and its GID index.
   * \param arena the arena whose landing slots a passive read lands in.
   * \throws `EnvironmentError` (`verbs-setup`) when a queue pair cannot be created or connected.
   */
  ReadChannel(BaseContext &context, const system::Cluster &cluster, const system::NetworkInterface &interface,
              mem::BufferedArena &arena);

  /**
   * Post a one-sided READ of `length` bytes from the peer's landing slot at `remote_address` into the local landing
   * slot `local_slot`. The completion arrives on the shared send queue with WorkRequestID(READ, local_slot).
   * \throws `ConfigError` (`payload-too-large`) when `length` is past the slot.
   * \throws `LogicError` (`unknown-position`) when the target is a peer this channel has no pair for.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_read(net::Position target, std::uintptr_t remote_address, std::uint32_t rkey, std::size_t local_slot,
                 std::size_t length);

  /**
   * Post a one-sided READ of a single 64-bit word of a node's atomic plane.
   * \param target the position of the peer owning the word, or this node's own position to reach its plane through
   *        the loopback pair.
   * \param word the word index inside the target's atomic plane.
   * \param landing the local 8-byte destination; must sit in a registered region.
   * \param landing_lkey the local key of the destination region.
   * \param wr_id the work request identifier the completion carries.
   * \throws `ConfigError` (`plane-unsupported`) when the target is this node and the loopback pair was never built
   *         (a device without one-sided atomics).
   * \throws `LogicError` (`unknown-position`) when the target is a peer this channel has no pair for.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_read_word(net::Position target, std::size_t word, std::uint64_t *landing, std::uint32_t landing_lkey,
                      std::uint64_t wr_id);

  /**
   * Post a one-sided compare-and-swap on a single 64-bit word of a node's atomic plane. The value the responder found
   * lands in `landing`.
   * \param target the position of the peer owning the word, or this node's own position to reach its plane through
   *        the loopback pair.
   * \param word the word index inside the target's atomic plane.
   * \param compare the value the word is expected to hold.
   * \param swap the value written when the comparison succeeds.
   * \param landing the local 8-byte destination for the value the responder found; must sit in a registered region.
   * \param landing_lkey the local key of the destination region.
   * \param wr_id the work request identifier the completion carries.
   * \throws `ConfigError` (`plane-unsupported`) when the target is this node and the loopback pair was never built
   *         (a device without one-sided atomics).
   * \throws `LogicError` (`unknown-position`) when the target is a peer this channel has no pair for.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_cas_word(net::Position target, std::size_t word, std::uint64_t compare, std::uint64_t swap,
                     std::uint64_t *landing, std::uint32_t landing_lkey, std::uint64_t wr_id);

  /**
   * Post a one-sided WRITE of a single 64-bit word into a node's atomic plane. Unlike CAS this is unconditional and
   * returns nothing; it is how `OneSided::write_word` publishes a value without a round of reads.
   * \param target the position of the peer owning the word, or this node's own position to reach its plane through
   *        the loopback pair.
   * \param word the word index inside the target's atomic plane.
   * \param source the local 8-byte source; must sit in a registered region (the backend passes the operation's own
   *        landing slot).
   * \param source_lkey the local key of the source region.
   * \param wr_id the work request identifier the completion carries.
   * \throws `ConfigError` (`plane-unsupported`) when the target is this node and the loopback pair was never built
   *         (a device without one-sided atomics).
   * \throws `LogicError` (`unknown-position`) when the target is a peer this channel has no pair for.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void post_write_word(net::Position target, std::size_t word, const std::uint64_t *source, std::uint32_t source_lkey,
                       std::uint64_t wr_id);

  /**
   * Where a remote's atomic word lives, as advertised during the handshake.
   * \param target the position of the peer owning the word.
   * \param word the word index inside the peer's atomic plane.
   * \return the peer's atomic rkey and the virtual address of that word.
   */
  [[nodiscard]] std::pair<std::uint32_t, std::uintptr_t> remote_atomic_info(net::Position target,
                                                                            std::size_t word) const;

  /**
   * How many atomic words a remote advertised. Zero means the peer cannot serve one-sided atomics
   * (`BaseContext::atomic_capable()` false there) or hosts no replica, so no atomic operation may be issued against
   * it.
   * \param target the peer's position.
   * \return the peer's advertised word count, 0 when it serves no atomics.
   */
  [[nodiscard]] std::uint32_t remote_atomic_words(net::Position target) const;

  /**
   * A peer's position, checked to be a slot of this channel. This is the index of every per-peer slot the channel
   * owns, and the index of the peer's landing ring. The per-operation slot within that ring is picked by
   * `LandingRing::acquire`, so a position never names a landing word directly.
   * \param target the peer's position.
   * \return its position, in `[0, cluster.size())`.
   * \throws `LogicError` (`unknown-position`) when the peer took no part in this channel's handshake (a remote of
   *         another cluster, or one added afterwards).
   */
  [[nodiscard]] std::size_t peer_position(net::Position target) const;

  /** The peer behind one of this channel's RC pairs, by the pair's local number (what a completion carries in
   * `wc.qp_num`); nothing for the self pair or an unknown number. */
  [[nodiscard]] std::optional<net::Position> position_of_qpn(std::uint32_t local_qpn) const;

 private:
  /** The per-peer pairs' retry policy by the device, said at INFO on a software device. */
  static RCQueuePair::RetryPolicy peer_retry_policy_for(const system::NetworkInterface &interface);

  /** Create one RC pair per remote at its position, put in INIT so its number can be advertised. */
  void create_peer_pairs(const net::RdmaPort &port);

  /** Create the loopback pair and connect it to itself with the patient retry policy. */
  void create_loopback_pair(const net::RdmaPort &port);

  /** The words this node advertises: the plane's, or zero when the device has no atomics or the node is a client. */
  [[nodiscard]] std::uint32_t advertised_words() const;

  /** Run the read handshake round: each pair's number and this node's plane advertised, every pair connected. */
  void exchange_handshakes(const net::RdmaPort &port, const RCQueuePair::RetryPolicy &peer_retry_policy);

  /**
   * The queue pair carrying one-sided traffic towards a target.
   * \param target the peer's position, or this node's own for itself.
   * \return the per-remote RC pair, or the loopback self-QP for this node's own position.
   * \throws `ConfigError` (`plane-unsupported`) when the self-QP was never built (this node's device cannot serve
   *         atomics, so it cannot serve itself either).
   * \throws `LogicError` (`unknown-position`) when the target is a peer this channel has no pair for.
   */
  RCQueuePair &atomic_pair_for(net::Position target);

  /**
   * Where a target's atomic word lives.
   * \param target the peer's position, or this node's own for its own plane.
   * \param word the word index inside that plane.
   * \return the {rkey, virtual address} pair the one-sided verb needs.
   */
  [[nodiscard]] std::pair<std::uint32_t, std::uintptr_t> atomic_target_of(net::Position target, std::size_t word) const;

  // The context this channel builds on. It outlives the channel, since Backend declares it first, and gives the
  // atomic region's keys and base address when the one-sided verbs post from here.
  BaseContext &m_context;
  // The cluster this channel's slots were built from. It outlives the backend and is neither copied nor moved, so the
  // reference stays valid. \see peer_position
  const system::Cluster &m_cluster;
  mem::BufferedArena &m_arena;
  // One RC pair per peer, at the peer's position; this node's own slot is an empty pair.
  std::vector<RCQueuePair> m_qps;
  // The loopback queue pair, connected to itself: its own LID, GID and pair number. A node runs one-sided operations
  // against its own atomic words on the path it uses for a peer, so the local replica needs no special case. Empty
  // when the device cannot serve atomics, and never advertised, since no peer addresses it.
  std::optional<RCQueuePair> m_self_qp;
  // Each remote's atomic plane, indexed by the peer's position like m_qps. \see peer_position
  std::vector<std::uint32_t> m_atomic_rkeys;
  std::vector<std::uintptr_t> m_atomic_bases;
  std::vector<std::uint32_t> m_atomic_words;
};

}  // namespace commpass::backends::rdma
