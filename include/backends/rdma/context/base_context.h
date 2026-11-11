#pragma once

#include "backends/rdma/completion_queue.h"
#include "backends/rdma/ibutils.h"
#include "mem/buffered_arena.h"
#include "net/frame.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <infiniband/verbs.h>
#include <memory>
#include <optional>
#include <vector>

/*
 * The base of the RDMA contexts (layer 7, backends/rdma): the device, the protection domain, the arena's regions,
 * the two completion queues and the work request id every post carries. The regions are the receive and send areas
 * with local access, the landing area with remote access, and the atomic word plane; the receive queue has an event
 * channel. The UC context (the data path) and the dormant UD context derive from it; the read channel and the
 * multicast channel borrow its resources. The bootstrap rounds' payload sizes are declared here, once, for the three
 * files that exchange them.
 */

namespace commpass::backends::rdma {

/**
 * The bootstrap rounds' payload sizes. The RDMA setup runs up to three `discovery::exchange` rounds on the one
 * discovery channel: the dormant UD context's queue pair number, the UC handshake, the read channel's. The exchange
 * drops a payload whose length is not the round's, so the sizes are what keeps a straggling reply of one round out
 * of the next. The three must differ, asserted here once and against each struct where it is defined.
 */
inline constexpr std::size_t UD_QPN_ROUND_BYTES = 4;
inline constexpr std::size_t UC_HANDSHAKE_BYTES = 16;
inline constexpr std::size_t READ_HANDSHAKE_BYTES = 20;
static_assert(UD_QPN_ROUND_BYTES != UC_HANDSHAKE_BYTES && UC_HANDSHAKE_BYTES != READ_HANDSHAKE_BYTES
                  && UD_QPN_ROUND_BYTES != READ_HANDSHAKE_BYTES,
              "the three bootstrap rounds are told apart by their payload sizes alone");

/**
 * The 64-bit work request id a post carries and its completion returns. It holds the request's kind, the arena slot
 * or landing slot it concerns, and the landing slot's generation for the one-sided kinds. This class packs the three
 * into the integer and reads them back.
 */
class WorkRequestID {
 public:
  /** What a work request is; its completion is routed by it. */
  enum Type {
    /** A send of a SEND slot. */
    SEND = 0,
    /** A receive posted on a RECEIVE slot. */
    RECEIVE = 1,
    /** A send of a RECEIVE slot: a received buffer sent back. */
    RETX = 2,
    /** A one-sided RDMA READ of a peer's landing slot. It completes on the send queue; `queue_index` is the local
     * landing slot the data arrives in, and nothing is released for it. */
    READ = 3,
    /** A one-sided read of a word of a remote atomic plane. It completes on the send queue; `queue_index` is the
     * global landing slot the value lands in, not an arena slot. */
    ATOMIC_READ = 4,
    /** A one-sided compare-and-swap on a word of a remote atomic plane. It completes on the send queue;
     * `queue_index` is the global landing slot that receives the value the responder found. */
    ATOMIC_CAS = 5,
    /** A one-sided RDMA WRITE into a word of a remote atomic plane, sourced from the initiator's own landing slot,
     * which `queue_index` names. Distinct from SEND, so the drain does not release an arena SEND slot for it. */
    WRITE_1S = 6,
  };

 private:
  /**
   * The layout of the 64 bits: the kind at byte 0, a padding byte, the slot at bytes 2-3, the generation at bytes
   * 4-7 (the `static_assert`s below pin the offsets).
   *
   * The one-sided kinds add the generation to the pair every two-sided request needs. A landing slot is reused, so
   * the slot alone names a place, not an operation. The generation the `LandingRing` hands out with each acquisition
   * tells a completion of a released slot from the slot's next operation. Such a completion is dropped, not read as
   * another operation's result.
   */
  struct Fields {
    /** The kind of work request (`Type`). */
    std::uint8_t type;

    /** Explicit padding, so that `queue_index` keeps its natural offset (2) and `generation` its own (4). */
    std::uint8_t reserved;

    /** The index of the buffer in the arena, or, for the one-sided kinds, the global landing slot the operation
     * owns. */
    std::uint16_t queue_index;

    /** The landing slot's generation. One-sided kinds only; 0 on every two-sided request, and never a live ticket's
     * value. \see LandingRing */
    std::uint32_t generation;
  } __attribute__((packed));

  static_assert(sizeof(Fields) == sizeof(std::uint64_t));
  static_assert(offsetof(Fields, type) == 0);
  static_assert(offsetof(Fields, queue_index) == 2);
  static_assert(offsetof(Fields, generation) == 4);

  Fields m_fields;

  /** The fields packed in `id`: the integer's bytes read as the struct. */
  static Fields fields_of(std::uint64_t id) noexcept {
    Fields fields{};
    std::memcpy(&fields, &id, sizeof(fields));
    return fields;
  }

 public:
  /** The id of a two-sided request: its kind and its arena slot. The generation is 0, as on every two-sided request. */
  WorkRequestID(Type type, std::uint16_t slot) : m_fields({static_cast<std::uint8_t>(type), 0, slot, 0}) {}

  /**
   * The id of a one-sided request: the landing slot and the generation the ring handed out with it, which together
   * identify the operation.
   * \param type one of ATOMIC_READ / ATOMIC_CAS / WRITE_1S.
   * \param slot the global landing slot the operation owns.
   * \param generation that slot's generation at acquisition time.
   */
  WorkRequestID(Type type, std::uint16_t slot, std::uint32_t generation)
      : m_fields({static_cast<std::uint8_t>(type), 0, slot, generation}) {}

  /** The id a completion returned, read back from its 64-bit integer. */
  explicit WorkRequestID(std::uint64_t id) : m_fields(fields_of(id)) {}

  /** The id as the 64-bit integer a post carries: the struct's bytes read as the integer. Not explicit: a post takes
   * the id where libibverbs takes its `wr_id`. */
  // NOLINTNEXTLINE(cppcoreguidelines-explicit-constructor,misc-explicit-constructor): the conversion is the point
  operator std::uint64_t() const {
    std::uint64_t id = 0;
    std::memcpy(&id, &m_fields, sizeof(id));
    return id;
  }

  /** The request's kind. */
  [[nodiscard]] Type type() const { return static_cast<Type>(m_fields.type); }

  /** The arena slot the request concerns, or the global landing slot for the one-sided atomic kinds. */
  [[nodiscard]] std::uint16_t queue_index() const { return m_fields.queue_index; }

  /** The landing slot's generation: nonzero only for the one-sided atomic kinds. \see LandingRing */
  [[nodiscard]] std::uint32_t generation() const { return m_fields.generation; }
};

/** One flag per receive slot: whether a receive is posted on it and not yet completed; as many as the geometry's
 * receive slots. */
class PendingSlots {
 private:
  std::vector<std::uint8_t> m_flags;

 public:
  /** `slots` flags, none set. */
  explicit PendingSlots(std::size_t slots) : m_flags(slots, 0) {}

  /** Whether a receive is posted on `slot`. \throws `LogicError` (`out-of-range`) when `slot` is past the pool. */
  [[nodiscard]] bool test(std::size_t slot) const { return m_flags[checked(slot)] != 0; }

  /** Mark a receive posted on `slot`. \throws `LogicError` (`out-of-range`) when `slot` is past the pool. */
  void set(std::size_t slot) { m_flags[checked(slot)] = 1; }

  /** Clear the mark of `slot`: its receive completed. \throws `LogicError` (`out-of-range`) when `slot` is past the
   * pool. */
  void reset(std::size_t slot) { m_flags[checked(slot)] = 0; }

  /** The pool's slots. */
  [[nodiscard]] std::size_t size() const noexcept { return m_flags.size(); }

 private:
  /** `slot` when it is one of the pool's. \throws `LogicError` (`out-of-range`) when `slot` is past the pool. */
  [[nodiscard]] std::size_t checked(std::size_t slot) const {
    if (slot >= m_flags.size()) [[unlikely]] {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "RDMA: a receive slot past the pool");
    }
    return slot;
  }
};

/**
 * The resources every RDMA transport of this backend shares: the device, the protection domain, the registered
 * regions, the two completion queues and the atomic word plane. A derived context adds what its transport needs. UC
 * keeps one queue pair per peer on a shared receive queue. UD keeps one queue pair and an address handle per peer. The
 * backend posts and polls through the context.
 */
class BaseContext {
 protected:
  static constexpr std::uint32_t PRIORITY = 0;

  // The cluster whose peers this context reaches.
  const system::Cluster &m_cluster;
  // The RECEIVE slots with a receive posted and not yet completed: one flag per slot of the arena's receive area.
  PendingSlots m_pending_receive_request;
  // The flags every send is posted with: IBV_SEND_SIGNALED, so each send completes on the send queue.
  int m_send_flags = 0;

  // The interface whose RDMA device and port the context uses.
  const system::NetworkInterface &m_interface;
  // The arena whose areas the regions below register.
  mem::BufferedArena &m_arena;

  // The opened device.
  std::unique_ptr<ibv_context, decltype(&ibv_close_device)> m_context;
  // The protection domain every region and queue pair of the context belongs to.
  std::unique_ptr<ibv_pd, decltype(&ibv_dealloc_pd)> m_pd;
  // The arena's receive and send areas as one region with local access only: no key a peer holds reaches these bytes.
  std::unique_ptr<ibv_mr, decltype(&ibv_dereg_mr)> m_mr;
  // The landing area as its own region, the one with remote access. Its rkey is what the handshake advertises, so a
  // peer's RemoteMemory::write and RemoteMemory::read reach the landing slots and nothing else.
  std::unique_ptr<ibv_mr, decltype(&ibv_dereg_mr)> m_passive_mr;
  // The one-sided atomic word plane: ATOMIC_DATA_WORDS data words followed by ATOMIC_SCRATCH_WORDS landing words. The
  // landing words are one ring of ATOMIC_SLOTS_PER_TARGET words per target, the peers indexed by their position and
  // the loopback pair owning the last ring (SELF_TARGET). A region of its own, registered for remote atomics; its
  // 64-bit words are aligned to eight bytes, as RDMA atomics require. Declared after m_pd, so that both are torn down
  // before it: ibv_dealloc_pd fails while a region is still registered. Declared before m_atomic_mr, so the storage
  // outlives its registration.
  std::unique_ptr<std::uint64_t[]> m_atomic_region;
  std::unique_ptr<ibv_mr, decltype(&ibv_dereg_mr)> m_atomic_mr{nullptr, &ibv_dereg_mr};
  // Whether peers may run atomics against this node's words: the device probe said yes and the region registered with
  // IBV_ACCESS_REMOTE_ATOMIC. \see atomic_capable
  bool m_atomic_capable{false};
  // Completion event channel attached to the RECEIVE CQ: the loop's readiness descriptor (Backend::readiness_fd, armed
  // and acknowledged by arm_readiness / acknowledge_readiness). Declared before m_receive_cq so that the CQ is
  // destroyed first (verbs requires destroying the CQ before the channel it was created with).
  std::unique_ptr<ibv_comp_channel, decltype(&ibv_destroy_comp_channel)> m_receive_channel;
  // The RECEIVE completion queue, bound to the channel above, and the SEND one (sends, re-sends, one-sided verbs and
  // passive reads complete there). A queue with a pair still attached refuses to destroy (EBUSY, logged by the
  // deleter), so every pair created on these dies first. The derived context's pairs are members of the derived
  // class. The read channel's pairs and the group's belong to the backend, which declares them after its context.
  CompletionQueue m_receive_cq;
  CompletionQueue m_send_cq;

  /**
   * Post a receive into `buffer` on the transport's receive queue: the shared receive queue for UC, the one pair for
   * UD.
   * \param buffer The buffer the frame is received into.
   * \param id The work request id the completion returns.
   */
  virtual void post_receive(const mem::ViewBuffer &buffer, WorkRequestID id) = 0;

  /**
   * Post a send of `buffer` to `peer`: on the peer's pair for UC, through the peer's address handle for UD.
   * \param peer The position of the peer the data will be sent to.
   * \param buffer The buffer to send.
   * \param id The work request id the completion returns.
   * \return false when the device refused the post
   */
  virtual bool post_send(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) = 0;

 public:
  /**
   * Open the interface's RDMA device and build the shared resources on it. They are the protection domain, the
   * regions over the arena, the event channel, the two completion queues and the atomic word plane.
   * \param cluster The cluster whose peers the context reaches.
   * \param interface The interface whose RDMA device is opened.
   * \param arena The arena whose areas are registered.
   * \param completion_vector the receive completion queue's vector (`SystemConfiguration::queues`); nullopt or
   *        beyond the device's count: 0 (a WARNING when beyond)
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses a resource.
   */
  BaseContext(const system::Cluster &cluster, const system::NetworkInterface &interface, mem::BufferedArena &arena,
              std::optional<unsigned> completion_vector = std::nullopt);

  /** The vector within the device's `num_comp_vectors`, else 0 with a WARNING; 0 without a device. */
  [[nodiscard]] static int completion_vector_for(ibv_context *context, std::optional<unsigned> completion_vector);
  virtual ~BaseContext() = default;

  /**
   * RECEIVE-area slots reserved for the multicast UD queue pair, the top of the area. A context posts
   * `[0, receive_slots - multicast_receive_slots_of(receive_slots))` to its own receive queue and the MulticastChannel
   * owns the rest. Half of whatever the geometry makes the area: a sender that multicasts every request puts them all
   * on the group, which must absorb the concurrency the unicast queues absorb. A ring smaller than the requests
   * outstanding overruns, and the group's frames are dropped.
   */
  [[nodiscard]] static constexpr std::size_t multicast_receive_slots_of(std::size_t receive_slots) noexcept {
    return receive_slots / 2;
  }

  /** The group's slots of this context's arena: `multicast_receive_slots_of(receive_slots)`. */
  [[nodiscard]] std::size_t multicast_receive_slots() const noexcept {
    return multicast_receive_slots_of(m_arena.receive_slots());
  }

  /**
   * The addressable words of the one-sided atomic plane, the ones a peer may read, write and CAS. They sit at the
   * front of the region, so word `w` lives at `atomic_base() + w * sizeof(std::uint64_t)`.
   */
  static constexpr std::size_t ATOMIC_DATA_WORDS = 128;

  /**
   * The words a register may take: every data word but the last. The last is the byte-order probe's (PROBE_WORD), so
   * the probe never writes a word a register lives in.
   */
  static constexpr std::size_t REGISTER_WORDS = ATOMIC_DATA_WORDS - 1;

  /** The byte-order probe's word: the plane's last, which no register gets. \see REGISTER_WORDS */
  static constexpr std::size_t PROBE_WORD = ATOMIC_DATA_WORDS - 1;

  /**
   * How many one-sided operations may be in flight towards one target at a time. A one-sided read or CAS cannot
   * deposit its result into an arbitrary local variable (the destination must live inside a registered region). So
   * every operation owns a private landing word for as long as it is outstanding, and a target's ring bounds how
   * many of those a single target can hold. Four is not a protocol limit: the register plane posts one operation per
   * target per batch. A ring runs dry only if four consecutive batches all abandoned their post to the same target,
   * which takes a device that stopped completing work. \see LandingRing
   */
  static constexpr std::size_t ATOMIC_SLOTS_PER_TARGET = 4;

  /**
   * How many targets have a landing ring: the peers, each at its position in the cluster
   * (`ReadChannel::peer_position`), plus this node itself at `SELF_TARGET`.
   */
  static constexpr std::size_t ATOMIC_TARGETS = 64;

  /**
   * The target index of the operations a node issues against itself over the loopback pair; no peer owns this ring.
   * It is the last one, so the peers keep the positions `[0, SELF_TARGET)`.
   */
  static constexpr std::size_t SELF_TARGET = ATOMIC_TARGETS - 1;

  /**
   * The landing ("scratch") words that follow the data words: one ring of `ATOMIC_SLOTS_PER_TARGET` words per target.
   * A word's global slot is `target * ATOMIC_SLOTS_PER_TARGET + i`: what a one-sided completion carries and the one
   * handle a caller uses.
   */
  static constexpr std::size_t ATOMIC_SCRATCH_WORDS = ATOMIC_TARGETS * ATOMIC_SLOTS_PER_TARGET;

  /** The device context, which the multicast channel shares. */
  [[nodiscard]] struct ibv_context *device_context() { return m_context.get(); }

  /** The protection domain, which the multicast channel and the read channel share. */
  [[nodiscard]] struct ibv_pd *pd() { return m_pd.get(); }

  /** The local key of the receive-and-send region (the RECEIVE and SEND slots). */
  [[nodiscard]] std::uint32_t lkey() const { return m_mr->lkey; }

  /** The local key of the landing region, where a passive read lands. */
  [[nodiscard]] std::uint32_t passive_lkey() const { return m_passive_mr->lkey; }

  /** The remote key of the landing region: the one the handshake advertises; it covers the landing area alone. */
  [[nodiscard]] std::uint32_t passive_rkey() const { return m_passive_mr->rkey; }

  /**
   * Whether peers may run one-sided atomics against this node's words: the region registered with the atomic access
   * and the device reports a non-`NONE` `atomic_cap` (`NetworkInterface::is_rdma_atomic_supported()`).
   *
   * The device probe is the half that decides. `ib_check_mr_access()` does not consult `atomic_cap`, so registering
   * with `IBV_ACCESS_REMOTE_ATOMIC` succeeds even on a device that cannot serve atomics. The failure would surface
   * only as the first incoming CAS killing the responder's queue pair. The region stays readable and writable either
   * way, so the backend constructs on any device; every atomic operation must be gated on this flag.
   * \return true if remote atomics are usable against this node's words.
   */
  [[nodiscard]] bool atomic_capable() const noexcept { return m_atomic_capable; }

  /**
   * Pointer to a local data word of the atomic plane.
   *
   * \warning A CPU load or store through this pointer is not atomic with respect to the NIC. Under `IBV_ATOMIC_HCA`
   * the device guarantees atomicity only among the operations it executes itself. So a local `*atomic_word(w) = v`
   * can interleave with an incoming CAS on the same word and lose it. A node that takes part in a one-sided protocol
   * must reach its own words the same way its peers do: through the loopback self queue pair
   * (`Backend::post_*_atomic_self`). That is the reason the self pair exists. Direct access is safe only for words no
   * peer can touch, or before the cluster is running.
   *
   * \param word the word index, in `[0, ATOMIC_DATA_WORDS)`.
   * \return a pointer to the word, valid for the lifetime of the context.
   */
  [[nodiscard]] std::uint64_t *atomic_word(std::size_t word) {
    assert(word < ATOMIC_DATA_WORDS);
    return &m_atomic_region[word];
  }

  /**
   * Pointer to a local landing word of the atomic plane.
   * \param scratch the global landing slot, in `[0, ATOMIC_SCRATCH_WORDS)`, as the `LandingRing` handed it out
   *        (`target * ATOMIC_SLOTS_PER_TARGET + i`). Not derivable from the target alone.
   * \return a pointer to the word, valid for the lifetime of the context.
   */
  [[nodiscard]] std::uint64_t *scratch_word(std::size_t scratch) {
    assert(scratch < ATOMIC_SCRATCH_WORDS);
    return &m_atomic_region[ATOMIC_DATA_WORDS + scratch];
  }

  /**
   * Read-only view of a local landing word, for callers that only inspect the result of a completed one-sided
   * operation.
   * \param scratch the global landing slot, in `[0, ATOMIC_SCRATCH_WORDS)`.
   * \return a pointer to the word, valid for the lifetime of the context.
   */
  [[nodiscard]] const std::uint64_t *scratch_word(std::size_t scratch) const {
    assert(scratch < ATOMIC_SCRATCH_WORDS);
    return &m_atomic_region[ATOMIC_DATA_WORDS + scratch];
  }

  /** \return the virtual address of the local atomic plane's word 0 (what peers address). */
  [[nodiscard]] std::uintptr_t atomic_base() const { return reinterpret_cast<std::uintptr_t>(m_atomic_region.get()); }

  /** \return the remote key of the atomic word region, to be advertised to peers. */
  [[nodiscard]] std::uint32_t atomic_rkey() const { return m_atomic_mr->rkey; }

  /** \return the local key of the atomic word region, for local SGEs targeting a scratch word. */
  [[nodiscard]] std::uint32_t atomic_lkey() const { return m_atomic_mr->lkey; }

  /** The receive completion queue (the loop blocks on its channel). */
  CompletionQueue &receive_cq() { return m_receive_cq; }

  [[nodiscard]] const CompletionQueue &receive_cq() const { return m_receive_cq; }

  /** The send completion queue: sends, re-sends, one-sided verbs and passive reads complete here. */
  CompletionQueue &send_cq() { return m_send_cq; }

  [[nodiscard]] const CompletionQueue &send_cq() const { return m_send_cq; }

  /** The RECEIVE slots with a receive posted and not yet completed (the multicast channel's slots are set by the
   * backend).
   */
  PendingSlots &pending_receive_request() { return m_pending_receive_request; }

  /**
   * Post a receive on arena RECEIVE slot `slot` unless one is already pending for it, and mark it pending.
   * \param slot The index of the buffer in the arena's receive area.
   * \throws `EnvironmentError` (`verbs-post`) when the device refuses the post.
   */
  void create_receive_request(std::size_t slot);

  /**
   * Post a send of `buffer` (a whole SEND slot, or a whole RECEIVE slot re-sent) to `peer`. The work request id names
   * the slot and whether it is a re-send, derived from the buffer's slot.
   * \param peer The position of the peer the data will be sent to.
   * \param buffer The buffer to send: a slot of the arena, from its start.
   * \return false when the device refused the post: the caller drops the frame and frees its slot
   * \throws `LogicError` (`foreign-buffer`) when the buffer is outside the arena or starts inside a slot.
   */
  [[nodiscard]] bool create_send_request(net::Position peer, const mem::ViewBuffer &buffer);

  /**
   * Post a send of `buffer` to `peer` under `id`, the caller naming the slot: what a frame re-sent from inside its
   * slot needs. A frame received through the multicast group starts after the GRH the fabric prepended. Its re-send
   * (an ack, an echo) goes out from the frame header on, while the id names the slot it lives in. A slot derived from
   * that slice would be refused by the arena as off a slot boundary.
   * \param peer The position of the peer the data will be sent to.
   * \param buffer The bytes to send, inside the arena, anywhere in the slot `id` names.
   * \param id The work request id: the slot and whether it is a re-send (`SEND` or `RETX`).
   * \return false when the device refused the post: the caller drops the frame and frees its slot
   */
  [[nodiscard]] bool create_send_request(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id);

  /** What a receive completion carried: the sender's position and the packet over the slot (the backend builds the
   * frame it owns from it). */
  struct Received {
    net::Position sender;
    net::Packet<mem::ViewBuffer> packet;
  };

  /**
   * The sender and the packet of a receive completion over `buffer`, or nothing when the completion names no peer.
   * That is a UD datagram from a queue pair outside the cluster: dropped and counted by the dispatcher. The child
   * class decides how the remote is found and how the packet is shaped. UD: by the queue pair the completion names,
   * with a GRH on the packet. UC: by the queue pair's number, with no extra header. The backend turns it into the
   * frame it owns (`frame_for`).
   */
  virtual std::optional<Received> received(const ibv_wc &completion, mem::ViewBuffer &&buffer) = 0;
};

}  // namespace commpass::backends::rdma
