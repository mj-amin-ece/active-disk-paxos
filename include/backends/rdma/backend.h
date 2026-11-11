#pragma once

#include "backends/backend.h"
#include "backends/multicast.h"
#include "backends/one_sided.h"
#include "backends/rdma/atomic_order.h"
#include "backends/rdma/completion_queue.h"
#include "backends/rdma/context/landing_ring.h"
#include "backends/rdma/context/uc_context.h"
#include "backends/rdma/context/ud_context.h"
#include "backends/rdma/multicast.h"
#include "backends/rdma/read_channel.h"
#include "backends/rdma/send_fanout.h"
#include "backends/registry.h"
#include "backends/remote_memory.h"
#include "net/header/gr_header.h"

/*
 * The RDMA backend (layer 7, backends/rdma): the two-sided data path over the UC context, the receive as one poll of
 * its queue, and the one-sided plane over the read channel. A send is one post to the peer's pair, a broadcast one
 * per peer, a multicast one post to the hardware group when the cluster has one. The one-sided plane: the passive
 * writes and reads into the landing area, the atomic words with their landing ring, the blocking verbs and the
 * posted ones the engine batches. One drain of the send queue routes every completion to its owner. The registry
 * builds it first in priority, on a host with an RDMA port.
 */

namespace test_support {
struct RdmaAccess;  // tests/support/rdma_access.h
}  // namespace test_support

namespace commpass::backends::rdma {

class Backend : public backends::Backend,
                public backends::OneSided,
                public backends::Multicast,
                public backends::RemoteMemory {
 private:
  /** The headers of a frame received through the multicast group: the GRH the fabric prepends, then the frame header.
   */
  using MulticastHeaders = net::HeadersTuple<net::GRHeader, net::FrameHeader>;

  const system::Cluster &m_cluster;

  /** The arena, built from `Options::arena`: every depth below follows it. */
  mem::BufferedArena m_arena;
  UCContext m_context;
  // The hardware multicast channel, when the cluster has a group. It shares the context's protection domain, region
  // and queues, and its receive slots are the top `multicast_receive_slots` of the arena's RECEIVE area. Declared after
  // m_context, as m_read is: its pair must die before the queues it was created on, since a queue with a pair attached
  // refuses to destroy.
  std::unique_ptr<MulticastChannel> m_multicast;
  // One count per SEND slot and one per RECEIVE slot: a received buffer re-sent is broadcast through the same loop.
  // \see SendFanout
  SendFanout m_send_fanout;
  SendFanout m_retx_fanout;

  /** The first RECEIVE slot of the group's range under this arena's geometry
   * (`MulticastChannel::first_receive_slot_of`), what every repost path asks `receive_queue_of` with. */
  std::size_t m_first_group_slot;
  // What the constructor decided about hardware multicast (\see multicast_status).
  std::string m_multicast_status;

  /** The idle policy `SystemConfiguration::power_level` asked for. \see idle_policy */
  async::Policy m_wait{async::Policy::HIGH_THROUGHPUT};

  /** Handle a send-queue completion of a SEND or RETX: read the status, then free the slot (`complete_send`). */
  void complete_send_wc(const ibv_wc &completion);

  /** Release the slot of a SEND or RETX completion when its last completion arrived; other types are ignored. */
  void complete_send(const WorkRequestID &id);

  /**
   * Handle a send-queue completion of a one-sided kind (`drain_send_cq`): the operation is reaped, a failure marks its
   * peer unreachable, a straggler is freed unreported. The awaited slot completes its blocking verb; a live one reaches
   * the installed handler (counted in `reported`) before its slot is freed.
   */
  void complete_one_sided_wc(const ibv_wc &completion, std::size_t &reported);

  /**
   * Handle a send-queue completion of a passive READ (`drain_send_cq`). A failure marks the RC pair's peer unreachable,
   * the awaited ticket completes its `RemoteMemory::read`, and any other is counted as a completion nobody awaits.
   */
  void complete_passive_read_wc(const ibv_wc &completion, const WorkRequestID &id);
  friend struct ::test_support::RdmaAccess;  // a synthetic completion goes the way a real one would
                                             // (tests/support/rdma_access.h)
  /** Post a released RECEIVE slot back to the queue pair that owns it. \see receive_queue_of */
  void repost_receive(std::size_t slot);

  /** Set the cluster's flag for a peer a completion named dead, once. The completion is a send, a re-send, a one-sided
   * verb or a passive read with an error status. */
  void mark_unreachable(net::Position peer);

  /** Drop and count a frame whose post the device refused, and free its slot (a re-sent RECEIVE slot goes back to its
   * receive path). */
  void drop_unposted(mem::BufferedArena::BufferType area, std::size_t slot);
  // The read channel: one RC queue pair per remote, since READ needs RC, on the context's protection domain, regions
  // and send queue. Declared after m_context, as m_multicast is: its pairs die before the context's queues.
  std::unique_ptr<ReadChannel> m_read;

  /**
   * How this device presents atomic operands, decided by one loopback CAS at construction; the shims below apply it
   * on the way in and out.
   */
  AtomicByteOrder m_atomic_order{AtomicByteOrder::IDENTITY};

  /**
   * Probe the operand byte order: write a known value into the probe word (`BaseContext::PROBE_WORD`), CAS it through
   * the self-QP, read the operand order off the answer. A swapped order is confirmed with a second CAS and a READ.
   * \throws `EnvironmentError` (`atomic-byte-order`) when neither order explains the answer, or the confirmation
   *         fails.
   */
  void probe_atomic_byte_order();
  // Which landing word each in-flight one-sided operation owns, and which operation a completion naming a slot belongs
  // to. One ring per target, so operations towards different targets never contend. The generation it stamps into the
  // wr_id tells a completion of a released slot from the slot's next operation. \see LandingRing
  LandingRing m_landing{BaseContext::ATOMIC_TARGETS, BaseContext::ATOMIC_SLOTS_PER_TARGET};

  /** What a one-sided completion resolved to. \see reap_one_sided_wc */
  struct OneSidedCompletion {
    /** The global landing slot the completion named. */
    std::uint16_t slot{0};

    /** The target it was posted to. Meaningless unless `live`. */
    std::size_t target{0};

    /** The operation kind, as the ring recorded it. Meaningless unless `live`. */
    WorkRequestID::Type kind{WorkRequestID::ATOMIC_READ};

    /** Whether the device reported success. */
    bool ok{false};

    /**
     * Whether the slot still holds the operation the completion names. False means its slot was released already (a
     * duplicate, a stale generation): nobody is waiting for it and its landing word is not a result.
     */
    bool live{false};

    /** The ring's view, for `finish_one_sided`. */
    LandingRing::Reaped reaped{};
  };

  /**
   * Turn one receive completion into a frame and hand it to `sink`, counting it in `delivered`. A completion in error,
   * a bootstrap straggler and a foreign frame are counted and deliver nothing; this node's own group frame is dropped.
   * The slot goes back to its queue pair unless the sink took the frame or re-sent it.
   */
  void dispatch_receive_completion(const struct ibv_wc &completion, FrameSink &sink, std::size_t &delivered);

  /**
   * The completion that landed between the last poll and the arming of the completion channel (\see arm_readiness).
   * It raised no event, so it is taken off the queue there and delivered by the next poll.
   */
  std::optional<ibv_wc> m_stashed;

  /**
   * The landing-ring index of a one-sided operation towards `peer`. One ring per target, so concurrent operations
   * towards different peers cannot overwrite each other's result.
   * \param peer the target peer.
   * \return the target index: the peer's position in the cluster, checked by the read channel
   *         (`ReadChannel::peer_position`).
   * \throws `LogicError` (`unknown-position`) when the peer is unknown to the READ channel.
   * \throws `LogicError` (`out-of-range`) when its position is outside the landing plane (a cluster larger than
   *         BaseContext::SELF_TARGET peers).
   */
  [[nodiscard]] std::size_t target_index(net::Position peer) const;

  /**
   * Reject an atomic operation this node or the target cannot serve, before anything is posted.
   * \param target the target's position, or this node's own for itself.
   * \param word the word index the caller asked for.
   * \throws `ConfigError` (`plane-unsupported`) when the local device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when `word` is outside the target's advertised plane.
   */
  void check_atomic(net::Position target, std::size_t word) const;

  /**
   * Post one one-sided atomic operation: take a landing slot from the target's ring, let `post` put the work request
   * on the wire with the matching wr_id, and return the slot.
   * \param target the target's ring index (`target_index`, or SELF_TARGET).
   * \param kind the work-request type.
   * \param post posts the request, given the landing word and the wr_id.
   * \return the global landing slot the operation owns.
   * \throws `LogicError` (`landing-ring-exhausted`) when the target already holds
   *         `BaseContext::ATOMIC_SLOTS_PER_TARGET` unreaped operations.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post, after the slot is released. Whatever
   *         else `post` throws propagates the same way: a request that never reached the wire will never complete and
   *         would strand its slot for the life of the process.
   */
  template<typename Post>
  std::uint16_t post_one_sided(std::size_t target, WorkRequestID::Type kind, Post &&post) {
    // A template on the post: the verb's lambda inlines where a std::function would be built and called per post.
    const LandingRing::Ticket ticket = m_landing.acquire(target, kind);
    try {
      post(m_context.scratch_word(ticket.slot), WorkRequestID(kind, ticket.slot, ticket.generation));
    } catch (...) {
      m_landing.release(ticket.slot, ticket.generation);
      throw;
    }
    ++m_one_sided_outstanding;
    return ticket.slot;
  }

  /**
   * Identify one one-sided completion without freeing its slot: the single place a wr_id is turned back into an
   * operation. A CAS result is normalised in its landing word on the way, so every reader of that word sees host byte
   * order.
   *
   * The slot is not freed here because a consumer may still need to read the landing word. Every caller passes the
   * result to `finish_one_sided` once it is done with it.
   * \param completion a completion whose type is one of the one-sided atomic ones.
   * \return what the completion resolved to. \see OneSidedCompletion
   */
  OneSidedCompletion reap_one_sided_wc(const ibv_wc &completion);

  /** Release the landing slot of a completion `reap_one_sided_wc` returned. */
  void finish_one_sided(const OneSidedCompletion &completion);

  /**
   * Drain the send completion queue, the one place that does: one non-blocking pass that routes every completion by its
   * work-request type. SEND and RETX free their slot (`complete_send`). A one-sided completion is reaped, then either
   * completes the blocking convenience awaiting its slot (`m_awaited_slot`), reaches the installed handler when live,
   * or is freed unreported as a straggler. A passive READ completes the `RemoteMemory::read` awaiting its ticket
   * (`m_awaited_read`) or is counted in `Stats::foreign_completions`. Called by `poll` after the receive queue, at the
   * head of a post once per batch or when a pool runs low (`drain_before_post`), and by the blocking waits.
   * \return how many live one-sided completions reached the handler.
   */
  std::size_t drain_send_cq();

  /** Drain at a post's head, once per DRAIN_EVERY_POSTS posts or when the send or the receive pool is low (\see
   * DRAIN_EVERY_POSTS). */
  void drain_before_post();

  /** Refuse a wait nested in another. \throws `LogicError` (`nested-wait`) when a blocking verb's wait is in progress
   * (a blocking verb from inside the handler). */
  void refuse_nested_wait() const;

  /** Marks a blocking wait for its duration, exception paths included. */
  struct WaitGuard {
    bool &flag;

    /** Set `waiting` for as long as the guard lives. */
    explicit WaitGuard(bool &waiting) : flag(waiting) { flag = true; }

    ~WaitGuard() { flag = false; }

    WaitGuard(const WaitGuard &) = delete;
    WaitGuard &operator=(const WaitGuard &) = delete;
  };

  /**
   * Block until the one-sided operation holding `slot` completes, draining through `drain_send_cq`: every other
   * completion it meets goes to its owner. The slot is freed before this returns; its landing word still holds the
   * result until the next post.
   * \throws `LogicError` (`nested-wait`) when another blocking wait is in progress.
   * \throws `EnvironmentError` (`peer-unreachable`) when the operation's completion carries a failed status.
   */
  void await_slot(std::uint16_t slot);

  /** The handler `set_completion_handler` installed; empty when none. */
  std::function<void(const backends::OneSided::Completion &)> m_handler;

  /**
   * A blocking verb's wait is in progress (await_slot, RemoteMemory::read). The one drain runs the plane's handler
   * from inside that wait, and the backend has one await state. A blocking verb from inside the handler would nest a
   * second wait on it and return the outer wait with the inner's result, so it is refused (`LogicError`,
   * `nested-wait`). A handler may post.
   */
  bool m_awaiting{false};

  /**
   * One-sided operations posted and not yet completed: the completions `poll` must report promptly (the plane's
   * handler), so the per-poll drain runs on every poll while this is non-zero. With none outstanding a poll drains
   * once after a post, in the first poll that delivers no frame. A send's completion is otherwise reaped at the head
   * drain of a later post. Every one-sided work request is signaled, so the count comes back to zero.
   */
  std::uint64_t m_one_sided_outstanding{0};

  /** Posts since the send queue was last drained (\see DRAIN_EVERY_POSTS); every drain resets it. */
  std::size_t m_posts_since_drain{0};

  /** The receive queue's completions of one poll; a member so that no poll zeroes 1.5 KB (the backend is polled by one
   * thread, never re-entrantly). */
  std::array<ibv_wc, static_cast<std::size_t>(CompletionQueue::POLL_BATCH)> m_receive_wc{};

  /** The slot a blocking convenience is waiting for, and what its completion said. */
  std::optional<std::uint16_t> m_awaited_slot;
  bool m_awaited_done{false};
  bool m_awaited_ok{false};

  /** The local passive slot a `RemoteMemory::read` is waiting for, and what its completion said. */
  std::optional<std::size_t> m_awaited_read;
  bool m_awaited_read_done{false};
  bool m_awaited_read_ok{false};

 public:
  using backends::Backend::send;

  /**
   * Build the backend on `interface`: the arena, the UC context, the multicast channel when the cluster takes a
   * group, then the read channel. The UC context and the read channel each run a handshake round with the peers here.
   * \param multicast AUTO: attach a hardware multicast group on the cluster interface's port when every node's port
   *        is an active Ethernet port (the cluster-wide decision), else the unicast loop (logged). OFF: always the
   *        loop. \see multicast_status
   * \param wait the idle policy the loop waits by (`SystemConfiguration::power_level`). HIGH_THROUGHPUT spins,
   *        BALANCED polls for the grace then blocks on the completion channel, LOW_POWER blocks on it at once.
   * \throws `ConfigError` (`peer-record`) when a peer's record advertises another arena geometry (the landing layout
   *         is cluster-wide).
   */
  Backend(const system::Cluster &cluster, system::NetworkInterface &interface,
          RdmaMulticast multicast = RdmaMulticast::AUTO, async::Policy wait = async::Policy::HIGH_THROUGHPUT,
          std::optional<unsigned> queue = std::nullopt, const mem::ArenaGeometry &arena = {});

  /**
   * A loop that blocked on the completion channel may leave an event armed and never read when it stops. Harmless:
   * the kernel discards the unread events of a queue when it is destroyed, and every event the loop reads
   * (acknowledge_readiness) is acknowledged at once, so nothing holds the destroy. A destroy that still fails is a
   * WARNING (`CompletionQueue::Deleter`), never silent. Pinned by
   * `RdmaSendDrain.ABlockingRdmaLoopsLeftoverEventDoesNotHoldTheShutdown`.
   */
  ~Backend() override = default;

  /** The registry entry: needs an RDMA port on the interface; addresses any cluster. */
  static Entry registry_entry();

  /** The queue pair a RECEIVE slot belongs to. \see receive_queue_of */
  enum class ReceiveQueue : std::uint8_t { SHARED, GROUP };

  /**
   * The head drain's batch. Once this many posts have gone by without a drain, the next post (the 33rd) drains the
   * send completion queue at its head. One `ibv_poll_cq` per batch of posts instead of one per packet, the
   * batch's completions reaped in one poll (`CompletionQueue::POLL_BATCH`). A post also drains when fewer than this
   * many SEND slots, or fewer than this many RECEIVE slots, are free. A sender then does not run out of slots
   * (`ConfigError`, `capacity`) while completions are pending. The received frames a caller retains or re-sends hold
   * the receive pool until their RETX completion is reaped. A poll with a one-sided operation outstanding and the
   * blocking verbs drain as well. The first poll after a post that delivers no frame drains too (the post is counted
   * after the head drain, so one that ran it is no exception). So on a latency-bound path the count never reaches
   * this batch and the head drain does not run. The batch is the throughput path's (every poll delivering frames) and
   * the blocking loop's (no idle poll between a post and the block). A head drain on the critical path reaps a whole
   * batch inside one post, which the idle-poll drain avoids.
   */
  static constexpr std::size_t DRAIN_EVERY_POSTS = 32;

  /**
   * Which queue pair a released RECEIVE slot is posted back to. The multicast group's queue pair owns the top
   * `MulticastChannel::receive_slots` of the area when it exists; the UC shared receive queue takes the rest. Every
   * repost path asks this: a re-send's completion that gave a group slot to the shared queue would lose it to the
   * group for good.
   */
  [[nodiscard]] static constexpr ReceiveQueue receive_queue_of(std::size_t slot, bool group_attached,
                                                               std::size_t first_group_slot) noexcept {
    return group_attached && slot >= first_group_slot ? ReceiveQueue::GROUP : ReceiveQueue::SHARED;
  }

  // The one-sided capability (backends::OneSided), over the posting and reaping surface below. A target equal to this
  // node's own position reaches its words through the loopback queue pair.
  [[nodiscard]] backends::OneSided *one_sided() noexcept override { return this; }

  [[nodiscard]] bool supported() const noexcept override { return atomic_supported(); }

  [[nodiscard]] std::size_t words() const override { return atomic_words(); }

  [[nodiscard]] std::size_t remote_words(net::Position target) const override { return remote_atomic_words(target); }

  std::uint16_t post_read(net::Position target, std::size_t word) override;
  std::uint16_t post_cas(net::Position target, std::size_t word, std::uint64_t compare, std::uint64_t swap) override;
  std::uint16_t post_write(net::Position target, std::size_t word, std::uint64_t value) override;

  [[nodiscard]] std::uint64_t landing_word(std::uint16_t slot) const override { return atomic_scratch(slot); }

  void set_completion_handler(std::function<void(const backends::OneSided::Completion &)> handler) override;

  /** What the constructor decided about hardware multicast: a group on which port, or why not. */
  [[nodiscard]] const std::string &multicast_status() const noexcept { return m_multicast_status; }

  // The multicast capability (backends::Multicast): the hardware group when the cluster has one. Without a group the
  // accessor returns null and `multicast(packet)` takes the unicast fan-out of `transmit_broadcast`. The base's
  // `multicast(packet)` and `multicast<T>` stay visible beside the accessor.
  using backends::Backend::multicast;

  [[nodiscard]] backends::Multicast *multicast() noexcept override { return m_multicast != nullptr ? this : nullptr; }

  /** True with the hardware group (its members alone receive). */
  [[nodiscard]] bool is_group() const noexcept override { return m_multicast != nullptr; }

  /** One post to the group's address handle (\see Multicast::transmit). */
  bool transmit(net::Packet<mem::ViewBuffer> &packet) override;

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t payload_bytes) override;
  net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_bytes) override;
  bool transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) override;
  bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) override;

  /**
   * Dispatch the stashed completion, then one `ibv_poll_cq` of up to `min(max, 32)` on the receive queue, then run the
   * one send-queue drain. The drain runs while a one-sided operation is outstanding, or once in the first poll after a
   * post that delivers no frame. That reaps the send completions off the critical path instead of batching them at a
   * later post's head.
   * \return the frames delivered plus the one-sided completions the drain reported to the handler.
   */
  std::size_t poll(std::size_t max, FrameSink &sink) override;

 protected:
  /** Re-post the taken receive slot on the receive queue. */
  void release_slot(std::size_t slot) noexcept override;

 public:
  /** The receive queue's completion channel. */
  [[nodiscard]] int readiness_fd() const noexcept override;

  /** `ibv_req_notify_cq`, then one poll that closes the race with a completion that landed before the arming (stashed,
   * \see m_stashed). */
  bool arm_readiness() override;

  /** `ibv_get_cq_event` and its acknowledgement. */
  void acknowledge_readiness() override;

  /**
   * The policy the constructor was given: `SystemConfiguration::power_level`, or HIGH_THROUGHPUT under AUTO, so the
   * RDMA receive spins by default. BALANCED and LOW_POWER let the loop block on the completion channel, which adds a
   * wake-up to an idle wait.
   */
  [[nodiscard]] async::Policy idle_policy() const noexcept override;

  // The remote-memory capability (backends::RemoteMemory): the arena's landing slots, a one-sided write into a peer's
  // and a one-sided read out of it.
  [[nodiscard]] backends::RemoteMemory *remote_memory() noexcept override { return this; }

  [[nodiscard]] std::size_t slots() const noexcept override { return m_arena.landing_slots(); }

  [[nodiscard]] mem::ViewBuffer buffer(std::size_t slot) const override;
  void write(net::Position peer, std::size_t slot, net::Packet<mem::ViewBuffer> &packet) override;
  void read(net::Position peer, std::size_t remote_slot, std::size_t local_slot, std::size_t length) override;
  using backends::RemoteMemory::write;  // the typed convenience beside the packet form

  /** Build the typed convenience's packet: `require_peer`, then a SEND slot (\see RemoteMemory::packet_for). */
  net::Packet<mem::ViewBuffer> packet_for(net::Position peer, std::size_t payload_bytes) override;

  // The blocking one-sided verbs are the three word verbs below and the passive read above. Each drains the send queue
  // until its own completion turns up, matched by landing slot. A batch completion met on the way goes to its owner,
  // the installed handler. A completion identifies the operation that posted it, so the two surfaces share one send
  // queue without a guard.

  /**
   * The local plane's size, what `OneSided::words()` returns: `REGISTER_WORDS`, the plane minus the probe's word, or 0
   * when this node cannot serve one-sided atomics (\see BaseContext::atomic_capable).
   */
  [[nodiscard]] std::size_t atomic_words() const;
  [[nodiscard]] std::uint64_t read_word(net::Position peer, std::size_t word) override;
  void write_word(net::Position peer, std::size_t word, std::uint64_t value) override;
  [[nodiscard]] std::uint64_t cas_word(net::Position peer, std::size_t word, std::uint64_t compare,
                                       std::uint64_t swap) override;

  /**
   * Whether this node's device can serve and issue one-sided atomics. False makes every `*_atomic` call throw, and
   * makes this node advertise a zero-word plane to its peers.
   * \return true when one-sided atomics are usable.
   */
  [[nodiscard]] bool atomic_supported() const;

  /**
   * How many atomic words a peer advertised in the read handshake. Every atomic operation towards that peer is bounded
   * against this number, which says more than the peer's NIC capability flag. A node whose atomic-flagged memory
   * registration fell back advertises 0 words while its flag still reads true, and so does a client. A protocol that
   * decides at setup time whether it may use one-sided atomics against a peer must ask this, not the flag. Otherwise it
   * picks a mode that throws on first use.
   * \param peer the peer to query.
   * \return the advertised word count; 0 means no atomic operation may be issued against that peer.
   * \throws `LogicError` (`unknown-position`) when the peer took no part in the READ channel's handshake (a remote of
   *         another cluster).
   */
  [[nodiscard]] std::uint32_t remote_atomic_words(net::Position peer) const;

  /**
   * Post a one-sided READ of a remote atomic word without waiting for it. The result lands in the landing slot this
   * call returns: the completion handler reports the same slot, and `atomic_scratch(slot)` reads the value. The slot
   * is opaque to callers: the target's landing ring hands it out, and nothing derives it from the peer alone.
   *
   * This is the pipelined counterpart of `OneSided::read_word`. A quorum protocol posts one operation per replica and
   * then reaps to its quorum, instead of paying one round trip per replica in sequence. An operation it stops caring
   * about may be left in flight. Its completion still reaches the handler, which skips a slot it tracks no more, and
   * the drain then frees the slot.
   *
   * \param peer The peer to read from.
   * \param word The word index in the peer's atomic plane.
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this peer already holds as many unreaped operations as
   *         `BaseContext::ATOMIC_SLOTS_PER_TARGET`. Only this peer is affected; posts elsewhere keep working.
   * \throws `LogicError` (`unknown-position`) when the peer is unknown to the READ channel.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the peer's advertised plane, or the peer's position
   *         is outside the landing plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  std::uint16_t post_read_atomic(net::Position peer, std::size_t word);

  /**
   * Post a one-sided CAS on a remote atomic word without waiting for it. The value the responder found lands in the
   * landing slot this call returns, which the completion handler reports back with the completion.
   * \param peer The peer holding the word.
   * \param word The word index in the peer's atomic plane.
   * \param compare The value the word is expected to hold.
   * \param swap The value written when the comparison succeeds.
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this peer's ring is full (\see post_read_atomic).
   * \throws `LogicError` (`unknown-position`) when the peer is unknown to the READ channel.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the peer's advertised plane, or the peer's position
   *         is outside the landing plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see post_read_atomic
   */
  std::uint16_t post_cas_atomic(net::Position peer, std::size_t word, std::uint64_t compare, std::uint64_t swap);

  /**
   * Post a one-sided WRITE of `value` into a remote atomic word without waiting for it. The result is only a
   * completion: a WRITE lands no value in its landing word. Its completion reaches the handler like the others, and
   * `atomic_scratch` must not be read for it.
   *
   * The value is staged in the operation's own landing slot, because the source of a one-sided write must itself sit
   * in a registered region and the write is not inline. The slot belongs to this operation alone until its completion
   * is reaped, so a later post towards the same peer cannot overwrite the source of this one.
   * \param peer The peer holding the word.
   * \param word The word index in the peer's atomic plane.
   * \param value The value to publish, written verbatim (a WRITE is byte-transparent, unlike a CAS operand).
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this peer's ring is full (\see post_read_atomic).
   * \throws `LogicError` (`unknown-position`) when the peer is unknown to the READ channel.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the peer's advertised plane, or the peer's position
   *         is outside the landing plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see post_read_atomic
   */
  std::uint16_t post_write_atomic(net::Position peer, std::size_t word, std::uint64_t value);

  /**
   * Post a one-sided READ of one of this node's own atomic words, over the loopback self queue pair. The result lands
   * in the returned slot, taken from the ring of `BaseContext::SELF_TARGET`.
   *
   * The local replica of a one-sided quorum protocol is reached this way so that it needs no special case: same post,
   * same completion, same drain.
   * \param word The word index in the local atomic plane.
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this node's own ring is full.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see post_read_atomic
   */
  std::uint16_t post_read_atomic_self(std::size_t word);

  /**
   * Post a one-sided CAS on one of this node's own atomic words, over the loopback self queue pair. The pre-swap
   * value lands in the returned slot.
   * \param word The word index in the local atomic plane.
   * \param compare The value the word is expected to hold.
   * \param swap The value written when the comparison succeeds.
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this node's own ring is full.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see post_read_atomic_self
   */
  std::uint16_t post_cas_atomic_self(std::size_t word, std::uint64_t compare, std::uint64_t swap);

  /**
   * Post a one-sided WRITE of `value` into one of this node's own atomic words, over the loopback self queue pair.
   * The result is only a completion: a WRITE lands no value in its landing word; its completion reaches the handler
   * like the others.
   *
   * The value is staged in the operation's own landing slot, under the same registered-source rule as
   * `post_write_atomic`.
   * \param word The word index in the local atomic plane.
   * \param value The value to publish, written verbatim.
   * \return The landing slot the operation owns until its completion is reaped.
   * \throws `LogicError` (`landing-ring-exhausted`) when this node's own ring is full.
   * \throws `ConfigError` (`plane-unsupported`) when this device has no one-sided atomics.
   * \throws `LogicError` (`out-of-range`) when the word is outside the plane.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   * \see post_write_atomic
   */
  std::uint16_t post_write_atomic_self(std::size_t word, std::uint64_t value);

  /**
   * Read a landing word: the result of a one-sided operation whose completion the handler has already reported.
   * Reading it earlier returns stale data.
   *
   * Only READ and CAS completions leave a result here. After a `WRITE_1S` completion the word holds the value this
   * node staged and sent, not anything fetched from the target. That is why the completion carries the operation's
   * kind beside the slot. A reader that went by the slot alone would take that staged source for the target's answer.
   * \param slot The landing slot: what the posting call returned, or what the completion handler reported for the
   *        operation. Opaque otherwise: never compute one from a peer.
   * \return The value in that landing word, in host byte order.
   * \throws `LogicError` (`out-of-range`) when `slot` is outside the landing plane. Same reasoning as the posting
   *         path: out of range would read a data word (or past the region) and look like a plausible result.
   */
  [[nodiscard]] std::uint64_t atomic_scratch(std::size_t slot) const;
};

}  // namespace commpass::backends::rdma
