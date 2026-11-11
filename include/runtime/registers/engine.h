#pragma once

#include "backends/backend.h"
#include "backends/one_sided.h"
#include "runtime/actions/routine_table.h"
#include "runtime/async/timer_handle.h"
#include "runtime/loop.h"
#include "runtime/registers/core.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

/*
 * The register engine (layer 8, runtime): the class behind `Commpass::create_register` and the `Register<T>`
 * handles. It reaches the one-sided plane through `backends::OneSided`, by pointer. The rdma headers, and
 * infiniband/verbs.h with them, stay out of this public header, so an application that includes commpass.h needs no
 * libibverbs.
 */

namespace test_support {
struct EngineAccess;  // tests/support/engine_access.h
}  // namespace test_support

namespace commpass::registers {

/**
 * The register engine owns every register's replica state and serves the replica side of the protocol through one
 * internal receive routine. It drives the client batches as state machines of the instance's loop.
 *
 * A batch is posted (its requests sent, or its one-sided operations posted), then completed by the loop. Replies
 * arrive as frames through the engine's routine, and one-sided completions through the plane's completion handler.
 * A retransmission and the deadline are timers of the loop. Several batches are in flight at once, keyed by their op
 * id (replies) and their landing slots (one-sided completions). The blocking `batch_await` steps the loop until its
 * batch completes, so it is a `Loop::step` with the loop's thread model: on the loop thread, outside a callback.
 * From a routine, a timer or a posted task it throws `LogicError` (`reentrant-step`). The asynchronous
 * `batch_await_async` is the form for a callback, and its completion callback runs on the loop thread. While a batch
 * waits, the node keeps serving as a replica and keeps running the application's routines.
 *
 * Both planes complete at the answer that fills the quorum and leave the stragglers behind. On the one-sided plane
 * that is safe because a completion carries the landing slot its post owns, with the kind and the outcome. The
 * engine matches the landing slot against the batches in use. A straggler dequeued later belongs to no batch in use:
 * the backend's drain recognises it as stale and frees it, and nobody reads it as the next batch's result.
 */
class Engine {
 public:
  /** Batches a node may hold open at once (each owns two of the loop's timers). */
  static constexpr std::size_t MAX_BATCHES_IN_FLIGHT = 64;

  /** The low bits of a generation that hold the batch's index (\see m_batch_states). */
  static constexpr unsigned BATCH_INDEX_BITS = 6;
  // One index per bit pattern of the low bits: the batch count is the power of two those bits span.
  static_assert(MAX_BATCHES_IN_FLIGHT == (std::size_t{1} << BATCH_INDEX_BITS),
                "a generation's low bits hold the batch's index");

  /**
   * A replica's refusal: it holds a register of another size or plane under a batch's id. The blocking await then
   * throws `ConfigError` (`register-mismatch`). The asynchronous form completes the batch with `false` and keeps the
   * refusal readable through `batch_mismatch`.
   */
  struct Mismatch {
    net::Position replica;
    std::size_t their_size;
    std::uint8_t their_plane;
  };

  /**
   * The constructor derives two identity spaces from the ascending sort of every node's (default IP, UDP port)
   * tuple, local and remotes, whatever their role. The port is what distinguishes two commpass processes on one
   * host.
   *
   * - the member space: every node's position in that sort. It is this node's `wid()` and the key of the
   *   per-sender tables (reply caches, sender resolution): any member, a CLIENT included, may be a client of ours.
   * - the replica space: the same sort filtered to `system::Role::MEMBER`. It is what `replicas()` counts and what
   *   every batch rank argument, vote bit, per-rank flag and one-sided word gate is indexed by. A CLIENT hosts
   *   nothing and is never counted in a quorum.
   *
   * On a cluster of MEMBER nodes only, the two spaces coincide.
   *
   * \param backend the chosen backend, or nullptr in single-node mode.
   * \param cluster the discovered cluster (the replica set is its MEMBER-role nodes; roles come from the discovery
   *        record).
   * \param loop the loop of the instance. Its routine table takes the routine of the engine, its timers run each
   *        batch's retransmission and deadline, and the blocking await steps it.
   */
  Engine(backends::Backend *backend, system::Cluster &cluster, runtime::Loop &loop);

  // The engine's routine and the plane's completion handler capture `this`, so a copy would leave two engines behind
  // one routine. The engine is owned by `Commpass` and used by reference: nothing needs a copy.
  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  /** Uninstalls the plane's completion handler: the backend outlives the engine (Impl's order) and must not call into
   * it. */
  ~Engine();

  /**
   * Create a register; the id is the hash of the name (`register_id`). Every node must create the same registers:
   * in any order for the message plane, in the same order for the one-sided plane, whose word index is consumed in
   * creation order.
   *
   * \param name the register name, unique per instance.
   * \param value_size the register value size in bytes.
   * \param options the per-register tunables.
   * \return the register id (the hash of its name).
   * \throws `ConfigError` (`register-config`) when the cluster has no replica, the size is 0 or above MAX_VALUE_SIZE,
   *         or the name exists. Also when a retransmission option is out of its range (\see RegisterOptions), or an
   *         explicit `Plane::ONE_SIDED` breaks a rule of the plane.
   * \throws `ConfigError` (`register-tag-collision`) when another name hashes to the same id.
   * \throws `ConfigError` (`plane-unsupported`) when an explicit `Plane::ONE_SIDED` names a plane this instance does
   *         not have.
   */
  std::uint16_t create(const std::string &name, std::size_t value_size, const RegisterOptions &options);

  // --- primitive batches ---------------------------------------------------
  //
  // A batch is one fan-out over one register: at most one operation per rank, then exactly one await, blocking or
  // asynchronous. Several may be open at once, up to MAX_BATCHES_IN_FLIGHT. Each is named by the generation that
  // begin_batch handed out. Every other batch_* call presents it, and the engine refuses one it does not know.
  // Without it, a Batch handle that was moved from or outlived its batch would operate on another batch. That batch
  // could be over another register, whose value_size the caller's T does not match: an out-of-bounds read rather
  // than a failed operation. The rule, in full:
  //
  //   - the mutating calls (batch_read, batch_write, batch_cas) and the awaits require a known batch that is open,
  //     that is, not yet completed;
  //   - succeeded, batch_value and batch_mismatch require a known batch, open or completed: the results live until
  //     end_batch, which the handle's destructor calls;
  //   - end_batch forgets the batch: a one-sided post still in flight stays in flight (the backend identifies its
  //     completion and frees it), and a late reply is counted as stale;
  //   - generation 0 is never issued: a handle that was moved from carries it, and every call presenting it throws.

  /**
   * Open a batch on `reg_id`, taking a fresh op id from this node's counter.
   * \param reg_id the register id returned by create().
   * \return the batch's generation: the token every other batch_* call must present. Strictly increasing, never 0.
   * \throws `LogicError` (`batch-state`) when MAX_BATCHES_IN_FLIGHT batches are open.
   * \throws `LogicError` (`register-use`) when `reg_id` names no register, or when a batch is already open on it
   *         (one batch in flight per register; a second register pipelines).
   */
  std::uint64_t begin_batch(std::uint16_t reg_id);

  /**
   * Add a READ of `rank`'s replica. A message-plane operation on this node's own rank is served inline, without a
   * packet.
   * \param generation the open batch's generation. \see begin_batch
   * \param rank the replica rank, below replicas().
   * \throws `LogicError` (`batch-state`) when the generation is stale, the batch is not open, the rank is out of
   *         range, or the rank already carries an operation.
   */
  void batch_read(std::uint64_t generation, std::size_t rank);

  /**
   * Add a WRITE of value_size bytes to `rank`'s replica.
   * \param generation the open batch's generation. \see begin_batch
   * \param rank the replica rank, below replicas().
   * \param value source of the written bytes (at least value_size).
   * \throws `LogicError` (`batch-state`) when the generation is stale, the batch is not open, the rank is out of
   *         range, or the rank already carries an operation (\see batch_read).
   */
  void batch_write(std::uint64_t generation, std::size_t rank, const void *value);

  /**
   * Add a CAS on `rank`'s replica: install `desired` iff the replica currently holds `expected`. The observed bytes
   * are the operation's result either way.
   * \param generation the open batch's generation. \see begin_batch
   * \param rank the replica rank, below replicas().
   * \param expected the compare operand, value_size bytes.
   * \param desired the swap operand, value_size bytes.
   * \throws `LogicError` (`batch-state`) when the generation is stale, the batch is not open, the rank is out of
   *         range, or the rank already carries an operation (\see batch_read).
   * \throws `ConfigError` (`payload-too-large`) when expected||desired does not fit one packet (message plane,
   *         values above MAX_VALUE_SIZE/2); the claim on the rank is undone.
   */
  void batch_cas(std::uint64_t generation, std::size_t rank, const void *expected, const void *desired);

  /**
   * Issue the batch and step the loop until `required_successes` of its operations have completed, the deadline
   * passed, or the batch failed. The batch is closed when this returns (or throws) whatever the outcome: a later reply
   * to it is counted as stale.
   *
   * The message plane sends every queued request, then re-sends the unanswered ones at the measured interval,
   * doubled per retransmission up to RegisterOptions::retransmit (a timer of the loop). Replicas replay their cached
   * reply instead of re-executing, so a retransmission is safe even for a CAS. The one-sided plane posts every
   * operation up front and never reposts; its completions reach the engine through the plane's handler. While the
   * loop is stepped the full action chain runs on every frame, so this node keeps serving as a replica.
   *
   * \param generation the open batch's generation. \see begin_batch
   * \param required_successes how many operations must succeed.
   * \param timeout std::nullopt = wait indefinitely.
   * \return true once `required_successes` operations succeeded; false iff the deadline expired before that many
   *         succeeded.
   * \throws `LogicError` (`reentrant-step`) when called from inside a routine, a timer or a posted task of the loop
   *         (use batch_await_async there).
   * \throws `LogicError` (`batch-state`) when the generation is stale, the batch is not open, the batch was already
   *         awaited, or `required_successes` exceeds the operations queued (the refusal closes the batch).
   * \throws `ConfigError` (`register-mismatch`) when a replica refused the register (\see Mismatch).
   * \throws `EnvironmentError` (`peer-unreachable`) when a replica the batch cannot do without is marked unreachable
   *         (at the issue or at a retransmission). On the one-sided plane it is also thrown when every posted
   *         operation completed and fewer than `required_successes` succeeded: a dead replica cannot be waited out.
   */
  bool batch_await(std::uint64_t generation, std::size_t required_successes,
                   std::optional<std::chrono::milliseconds> timeout);

  /**
   * Issue the batch and return at once: the asynchronous await. `on_complete(true)` runs on the loop thread at the
   * `required_successes`-th success. `on_complete(false)` runs at the deadline, when a replica refused the register
   * (\see batch_mismatch), or when the one-sided plane resolved every post short of `required_successes`. The batch is
   * closed when the callback runs; its results are readable from the callback and after it, until end_batch. The
   * callback may end the batch (destroy its handle).
   * \throws `LogicError` (`batch-state`) when the generation is stale, the batch is not open, the batch was already
   *         awaited, or `required_successes` exceeds the operations queued (the refusal closes the batch).
   */
  void batch_await_async(std::uint64_t generation, std::size_t required_successes,
                         std::function<void(bool)> on_complete, std::optional<std::chrono::milliseconds> timeout);

  /**
   * Whether the operation the batch queued at `rank` succeeded.
   * \param generation the generation of the batch whose results are meant: open, or completed and not yet ended.
   *        \see begin_batch
   * \param rank the replica rank, below replicas().
   * \return true if that rank's operation succeeded. Valid until end_batch.
   * \throws `LogicError` (`batch-state`) when the generation is stale or the rank is out of range.
   */
  [[nodiscard]] bool succeeded(std::uint64_t generation, std::size_t rank) const;

  /**
   * Copy out a rank's result: the bytes READ, or the bytes a CAS observed before any swap. Meaningless unless
   * succeeded(rank); a WRITE leaves it zero.
   * \param generation the results' generation. \see succeeded
   * \param rank the replica rank, below replicas().
   * \param out destination, at least value_size bytes.
   * \throws `LogicError` (`batch-state`) when the generation is stale or the rank is out of range.
   */
  void batch_value(std::uint64_t generation, std::size_t rank, void *out) const;

  /**
   * A replica's refusal recorded on the batch: the replica holds the register under another size or plane.
   * \return the replica's refusal that failed the batch, if any (\see Mismatch).
   * \throws `LogicError` (`batch-state`) when the generation is stale.
   */
  [[nodiscard]] std::optional<Mismatch> batch_mismatch(std::uint64_t generation) const;

  /**
   * Forget a batch: stop its timers, drop its results, and stop counting its answers. A late reply is a stale one;
   * a one-sided post still in flight is left in flight, its completion identified and freed by the backend. The
   * handle's destructor calls this. A no-op for a generation the engine does not know (a moved-from handle's 0
   * included).
   * \param generation the batch to forget. \see begin_batch
   */
  void end_batch(std::uint64_t generation) noexcept;

  /**
   * The rank this node holds as a replica.
   * \return this node's own replica rank (a valid batch `rank` argument).
   * \throws `LogicError` (`register-use`) when this is a CLIENT-role node, which hosts no value slot a rank could name
   *         ("this node is not a replica"). Use wid() for an identity that every node has.
   */
  [[nodiscard]] std::size_t self() const {
    if (!m_local_replica.has_value()) {
      throw LogicError(ErrorCode::REGISTER_USE, "this node is not a replica");
    }
    return *m_local_replica;
  }

  /**
   * This node's writer id: its position in the cluster-wide (IP, port) sort over all members, any role. Defined on
   * every node, a CLIENT included, and unique cluster-wide, which is what an algorithm wants for minting tags. It is
   * not a batch rank argument.
   * \return the writer id.
   */
  [[nodiscard]] std::uint16_t wid() const noexcept { return m_local_wid; }

  /** \return the number of replicas (the cluster's MEMBER-role nodes). */
  [[nodiscard]] std::size_t replicas() const { return m_replica_to_member.size(); }

  /** \return the number of members (every node, CLIENTs included). */
  [[nodiscard]] std::size_t members() const { return m_member_to_remote.size(); }

  /**
   * How many exactly-once reply-cache entries this node holds: one per (client, register) pair whose WRITE or CAS it
   * served. A client may have a batch in flight on several registers, so one entry per client would evict a reply
   * still awaited. \see m_replies
   * \return the entry count; 0 on a CLIENT, which never serves.
   */
  [[nodiscard]] std::size_t reply_cache_entries() const noexcept { return m_replies.size(); }

  /** Replies to a batch this node no longer waits for (completed, ended, or never its): dropped and counted. */
  [[nodiscard]] std::uint64_t stale_replies() const noexcept { return m_stale_replies; }

  /** Batches begun and not yet ended. */
  [[nodiscard]] std::size_t batches_in_flight() const noexcept {
    return MAX_BATCHES_IN_FLIGHT - m_free_batch_indices.size();
  }

  /**
   * The size of the values the register `reg_id` holds.
   * \param reg_id the register id returned by create().
   * \return that register's value size in bytes.
   * \throws `LogicError` (`register-use`) when `reg_id` names no register.
   */
  [[nodiscard]] std::size_t value_size(std::uint16_t reg_id) const { return register_of(reg_id).value_size; }

  /**
   * Whether one-sided registers can be created on this node at all: an RDMA backend, a local device that serves
   * atomics, and every replica peer advertising a non-empty atomic plane. Only replicas host words, so the 0 a
   * CLIENT remote advertises does not veto. It says nothing about how many words are left.
   * \return true when Plane::ONE_SIDED is available here.
   */
  [[nodiscard]] bool one_sided_supported() const;

  /**
   * How many further one-sided registers this cluster can host: the smallest atomic plane among this node's own and
   * the ones the replicas advertised, minus the words already handed out.
   * \return the remaining word count; 0 when one-sided mode is unsupported.
   */
  [[nodiscard]] std::size_t one_sided_words_left() const;

  /** The first one-sided gate a register of `value_size` bytes fails here: the reason, and whether the plane is missing
   * (`plane-unsupported`) or the register breaks a rule (`register-config`). */
  struct GateFailure {
    std::string reason;
    bool plane_missing;
  };

  /**
   * The one-sided gates in order: the shape, the backend's plane, the local atomics, a word left locally, a word
   * left on every replica's advertised plane. The first that fails for `value_size`, or nothing when every gate
   * holds. What `create` resolves `Plane::AUTO` by and what an explicit `Plane::ONE_SIDED` throws.
   */
  [[nodiscard]] std::optional<GateFailure> one_sided_gate(std::size_t value_size) const;

  /**
   * The plane `reg_id`'s register was resolved to at creation: MESSAGE or ONE_SIDED, never AUTO.
   * \throws `LogicError` (`register-use`) when `reg_id` names no register.
   */
  [[nodiscard]] Plane plane_of(std::uint16_t reg_id) const;

  /** Jacobson's estimator per replica rank: the smoothed round trip and its variance (the loop's clock); no sample
   * before the first reply. */
  struct RoundTrip {
    std::optional<std::chrono::nanoseconds> srtt;
    std::chrono::nanoseconds rttvar{0};
  };

  /** The smoothed round trip of the replica at `rank`, or nothing before a sample. */
  [[nodiscard]] std::optional<std::chrono::nanoseconds> round_trip(std::size_t rank) const;

  /**
   * The interval a batch on `reg_id` retransmits at: the slowest live replica's `srtt + 4 * rttvar`, clamped between
   * the register's `retransmit_floor` and its `retransmit` ceiling; the ceiling while no replica has a sample.
   */
  [[nodiscard]] std::chrono::nanoseconds retransmit_interval(std::uint16_t reg_id) const;

  /** Replicas this engine gave up (marked unreachable after a register's bound of silence). */
  [[nodiscard]] std::uint64_t give_ups() const noexcept { return m_give_ups; }

  /** Whether the engine's own give-up marked `rank`: what a probe's answer may clear. A mark the application or a
   * backend made is not the engine's. */
  [[nodiscard]] bool marked_by_engine(std::size_t rank) const;

  /**
   * Whether the replica at `rank` is dead for a batch on the given plane. On both planes: the cluster's flag,
   * `RemoteSystem::reachable`, which a failed backend completion, the application, or the give-up of this engine
   * sets false. On the one-sided plane also the engine's own retirement bit: set on the first failed completion,
   * final within a run, not cleared by a return over the message plane. Self is never dead.
   */
  [[nodiscard]] bool is_dead(std::size_t rank, Plane plane) const;

  /** PROBEs sent to replicas this engine gave up (one per such replica per ceiling while the mark stands). */
  [[nodiscard]] std::uint64_t probes_sent() const noexcept { return m_probes_sent; }

  /** PROBE_ACKs that cleared the engine's mark: the returns. */
  [[nodiscard]] std::uint64_t probes_answered() const noexcept { return m_probes_answered; }

  /** Whether `rank` is retired on the one-sided plane: its first failed completion set the bit, never cleared within
   * a run. */
  [[nodiscard]] bool retired(std::size_t rank) const;

 private:
  friend struct ::test_support::EngineAccess;  // the retirement and a probe's answer without a wire
                                               // (tests/support/engine_access.h)

  struct RegisterInfo {
    std::string name;
    std::size_t value_size;
    RegisterOptions options;
    bool one_sided;
    // The index of this register's word in the RDMA atomic plane, identical on every node because every node
    // creates its one-sided registers in the same order. Meaningless unless one_sided.
    std::size_t word_index;

    /** The message plane's value slot: the raw register bytes this replica serves. Sized 0 on a CLIENT-role node,
     * which never serves. */
    std::vector<std::uint8_t> value_slot;

    /**
     * The generation of this engine's batch open on the register, 0 when none: one batch in flight per register.
     * Set at begin_batch and cleared when that same batch closes, so a completed batch's handle ending later does
     * not free the register under the next batch.
     */
    std::uint64_t open_batch_generation{0};

    /**
     * Per replica rank: when this register's outstanding request to it was first sent since the rank's last frame
     * (zero: none outstanding), and when the first strike was taken (zero: none). The bound is the register's, so
     * the clock and the strikes are too: a register gives up only a replica it asked. Sized at create().
     */
    std::vector<async::SteadyTime> asked_at;
    std::vector<async::SteadyTime> struck_at;
  };

  /** One batch: one register, at most one op per rank, its own op id and timers. */
  struct BatchState {
    enum class Op : std::uint8_t { NONE, READ, WRITE, CAS };

    /** Open: takes operations and awaits, counts answers. False once completed, refused or abandoned. */
    bool active{false};

    /** The generation of the batch this state holds, stamped by begin_batch; 0 while the state is free. */
    std::uint64_t generation{0};
    std::uint16_t reg_id{0};

    /** The batch's register (begin_batch): the table's nodes stay put, so the pointer holds while the register lives;
     * one lookup per batch instead of one per step. */
    RegisterInfo *reg{nullptr};
    std::uint64_t op_id{0};
    bool one_sided{false};
    std::optional<Mismatch> mismatch;
    std::vector<Op> ops;                 ///< per rank
    std::vector<std::uint8_t> operands;  ///< per rank, 2*value_size (write: value; cas: expected||desired)
    std::vector<std::uint8_t> results;   ///< per rank, value_size

    /**
     * One-sided plane: the landing slot each rank's post owns, NO_LANDING_SLOT for a rank that carries no post or
     * whose post already resolved. A completion is matched against it: the batch in use that holds the completion's
     * landing slot owns the completion, at the rank that holds it.
     */
    std::vector<std::uint16_t> landing_slots;
    std::size_t queued{0};  ///< operations queued so far: the ceiling on `required_successes`
    std::uint64_t ok_mask{0};
    std::size_t ok_count{0};
    std::size_t posted{0};    ///< one-sided plane: posts made for this batch
    std::size_t resolved{0};  ///< one-sided plane: posts whose completion arrived (either way)

    // The message plane's retransmission, per rank.

    /** When the rank's request first went out (the round-trip sample's start). */
    std::vector<async::SteadyTime> first_sent;
    std::vector<bool> retransmitted;  ///< the rank's request went out more than once: its reply gives no sample (Karn)
    std::vector<std::size_t> retransmissions;  ///< how many times the rank's request was resent (the WARNING's figure)
    std::size_t retransmit_rounds{0};  ///< the batch's retransmission ticks so far: each doubles the next interval up
                                       ///< to the ceiling (Karn's backoff)

    /** The batch's index among MAX_BATCHES_IN_FLIGHT: which deadline and retransmit timers are its. */
    std::size_t batch_index{0};

    // The await and its outcome.

    bool awaiting{false};               ///< issued, waiting for the successes
    std::size_t required_successes{0};  ///< how many operations the await asked to succeed; `ok_count` is how many did
    bool done{false};
    bool ok{false};
    bool lost_quorum{false};  ///< every post resolved (one-sided plane), or a replica the batch needs is unreachable
                              ///< (both planes): fewer than `required_successes` can succeed
    std::optional<std::size_t> unreachable;  ///< the rank the batch could not do without, when that is why it failed
    std::function<void(bool)> on_complete;
  };

  /** `BatchState::landing_slots` entry for a rank with nothing in flight. */
  static constexpr std::uint16_t NO_LANDING_SLOT = 0xFFFF;

  /** Install the receive routine of the engine on the loop's table, keyed by the register header's tag and gated on the
   * size of the header. */
  void register_action();

  /**
   * Handle a frame of the registers' tag: the engine's routine. A probe is answered, and a probe's answer noted,
   * before anything else. The register the frame names is looked up, and a frame naming none is counted and dropped.
   * A request of another plane or size is refused (\see refuse_mismatched_request). The body length is then checked
   * against the kind. A reply of another length names a replica with another register and fails its batch
   * (\see Mismatch). A request of another length is garbage, and a truncated frame is dropped. Then a request is
   * served, an ERROR fails its batch, a reply is taken.
   */
  void handle(net::Frame<> &frame);

  /**
   * Refuse a request whose plane or value size is not this register's: the client configured another register under
   * this id. A serving node answers ERROR with its size and plane, so the client's batch fails at once
   * (\see Mismatch). A CLIENT answers nothing.
   * \return true when the frame is a request this register refuses (dropped either way); false for a reply, or a
   *         request of the right shape
   */
  bool refuse_mismatched_request(const net::Frame<> &frame, const RegisterHeader &header, const RegisterInfo &reg);

  /** The body a kind carries for `reg`: nothing (READ, WRITE_ACK, ERROR, PROBE, PROBE_ACK), one value (READ_REPLY,
   * WRITE, CAS_REPLY), two (CAS: expected||desired); nothing for a kind off the enum. */
  [[nodiscard]] static std::size_t body_bytes_of(MsgType type, const RegisterInfo &reg);

  /**
   * Record a replica's refusal of a batch's request, an ERROR or a reply of another size, on the batch the header
   * names. That batch fails at once when it is awaiting. From a position the batch posted nothing unanswered to, it is
   * a stale reply, counted: only the replica the batch asked can answer for its rank.
   * \param their_size the size the replica holds under this id (the ERROR's detail, or the reply's body length)
   */
  void fail_batch_by_mismatch(const RegisterHeader &header, net::Position sender, std::size_t their_size);

  /**
   * Take a reply to a batch's request. The sender resolves to its replica rank; a member that hosts no replica cannot
   * answer. The kind is matched against the operation posted at that rank; a replayed answer is whatever kind the
   * cached op was. The value is kept for a READ or a CAS, and the rank votes. The batch is completed when its await is
   * satisfied, and nothing touches it after that.
   */
  void take_reply(const net::Frame<> &frame, const RegisterHeader &header, const RegisterInfo &reg,
                  std::span<const std::uint8_t> value);

  /**
   * The exactly-once half of serving: whether the request was answered without executing it. A client never serves,
   * a one-sided register is not served by messages, a stale request is dropped, a retransmitted one gets its cached
   * reply.
   * \return true when the caller is done with the request.
   */
  [[nodiscard]] bool answered_without_executing(net::Frame<> &frame, const RegisterHeader &header,
                                                const RegisterInfo &reg);

  /** Execute the primitive on the value slot, cache its reply and send it from the cache: the execution half of
   * serving. */
  void execute_primitive(net::Frame<> &frame, const RegisterHeader &header, RegisterInfo &reg,
                         std::span<const std::uint8_t> value);

  /**
   * Serve one primitive request (READ, WRITE or CAS) exactly once. A retransmission gets the sender's cached reply,
   * a stale duplicate is dropped; otherwise the request is executed, its reply cached (WRITE and CAS only; a READ
   * bypasses the cache, \see ReplyCache) and sent from the cache. The two halves are `answered_without_executing`
   * and `execute_primitive`.
   * \param frame the request (its sender and register identify the reply-cache entry).
   * \param header the already-validated register header.
   * \param reg the target register.
   * \param value the request body: nothing for READ, the new bytes for WRITE, expected||desired for CAS.
   */
  void serve_primitive(net::Frame<> &frame, const RegisterHeader &header, RegisterInfo &reg,
                       std::span<const std::uint8_t> value);

  /** The sender's member rank. It is not a replica rank: a CLIENT sender has none. */
  [[nodiscard]] static std::size_t member_rank_of(net::Position sender) {
    return sender.index();  // the member rank is the position
  }

  /** The reply cache's key, one entry per (client, register): the sender's 16-bit position in the high 16 bits, the
   * register id in the low 16. */
  [[nodiscard]] static std::uint32_t reply_key(net::Position sender, std::uint16_t reg_id) noexcept {
    return (static_cast<std::uint32_t>(sender.value) << 16U) | reg_id;
  }

  /** The remote at a replica rank; nullptr iff it is this node's replica. */
  [[nodiscard]] const system::RemoteSystem *replica_remote(std::size_t rank) const {
    return m_member_to_remote[m_replica_to_member[rank]];
  }

  /** The position at a replica rank (this node's own for its replica). */
  [[nodiscard]] net::Position replica_position(std::size_t rank) const {
    return net::Position{static_cast<std::uint16_t>(m_replica_to_member[rank])};
  }

  /** One register message to `peer`: the frame header's tag, the register header (the plane this node's register lives
   * on), the body. */
  void send_to(net::Position peer, MsgType type, std::uint16_t reg_id, std::uint64_t op_id, std::uint64_t detail,
               std::span<const std::uint8_t> value);

  /**
   * The batch `generation` names.
   * \throws `LogicError` (`batch-state`) when the engine does not know the generation ("register batch handle is
   *         stale"): a moved-from handle's 0 included, or a batch already ended.
   */
  [[nodiscard]] BatchState &batch_of(std::uint64_t generation);
  [[nodiscard]] const BatchState &batch_of(std::uint64_t generation) const;

  /**
   * The register `reg_id` names.
   * \throws `LogicError` (`register-use`) when no register has the id ("register id names no register"): a handle
   *         built with a wrong id. `create_register<T>` is what names and sizes one.
   */
  [[nodiscard]] RegisterInfo &register_of(std::uint16_t reg_id);
  [[nodiscard]] const RegisterInfo &register_of(std::uint16_t reg_id) const;

  /** batch_of, and "register batch is closed" unless the batch is still open. */
  [[nodiscard]] BatchState &open_batch(std::uint64_t generation);

  /** The open batch a reply names by its op id and register, or nullptr (counted as stale). */
  [[nodiscard]] BatchState *batch_for_reply(const RegisterHeader &header);

  /**
   * Reserve `rank` in the batch for `operation`: a rank carries one operation per batch.
   * \return the batch's register.
   * \throws `LogicError` (`batch-state`) when the rank is out of range, the batch was already awaited, or the rank
   *         already carries an operation.
   */
  RegisterInfo &claim_batch_rank(BatchState &batch, std::size_t rank, BatchState::Op operation);

  /** Record `rank`'s operation as succeeded (idempotent). */
  static void mark_succeeded(BatchState &batch, std::size_t rank);

  /** The raw vote bit, for the engine's own use: no rank or generation check. */
  [[nodiscard]] static bool rank_succeeded(const BatchState &batch, std::size_t rank) {
    return ((batch.ok_mask >> rank) & 1U) != 0;
  }

  /** Check that `rank` is a replica rank. \throws `LogicError` (`batch-state`) when it is not. */
  void check_batch_rank(std::size_t rank) const;

  /** Send every remote operation of the batch that has not answered yet. */
  void send_batch_pending(BatchState &batch, RegisterInfo &reg);

  /** Post every one-sided operation of the batch (a rank whose landing ring is full is skipped and logged). */
  void post_one_sided(BatchState &batch, const RegisterInfo &reg);

  /** Arm the batch's deadline (when given) and, on the message plane, its retransmission cron. */
  void arm_batch_timers(BatchState &batch, const RegisterInfo &reg, std::optional<std::chrono::milliseconds> timeout);
  void stop_batch_timers(BatchState &batch);

  /** Close the batch: no more operations, awaits or answers; its timers stop. */
  void close_batch(BatchState &batch);

  /** How a batch ends: every operation answered, or a refusal, a dead replica or the deadline. */
  enum class Outcome : std::uint8_t { FAILED, SUCCEEDED };

  /** Complete an awaiting batch: close it, record the outcome, run its callback (which may end it: the batch is not
   * touched after). */
  void complete_batch(BatchState &batch, Outcome outcome);

  /** Complete the batch when its await is satisfied (the successes), or can never be. Must be the last use of `batch`
   * on its path. */
  void check_completion(BatchState &batch);

  /** Handle the firing of the loop's deadline timer of the batch at `batch_index`: an awaiting batch fails. */
  void on_deadline(std::size_t batch_index);

  /** Handle a tick of the loop's retransmission cron of the batch at `batch_index`. */
  void on_retransmit(std::size_t batch_index);

  /** Feed the rank's estimator one sample: a reply from `rank` to a request sent at `sent`, never retransmitted. */
  void sample_round_trip(std::size_t rank, async::SteadyTime sent);

  /** Arm the probe cron at the default ceiling (created on the first give-up, re-armed since). */
  void arm_probes();

  /** Send one PROBE to every replica the engine's mark stands on; stop the cron when no mark is left. */
  void send_probes();

  /** Note a PROBE_ACK from `sender` (\see note_alive), and count the return when the answer is what took the replica
   * back. */
  void note_probe_answer(net::Position sender);

  /** Set the rank's one-sided retirement bit, once, with its WARNING (a failed one-sided completion). */
  void retire(std::size_t rank);

  /**
   * Read `reg`'s outstanding requests against its bound (`give_up_after` ceilings), at a batch's issue and at a
   * retransmission tick. A rank the register asked, and that sent no frame for the bound, is given up at the second
   * of two such events at least a ceiling apart. One event alone may only show a stall of this node's own loop. The
   * poll between the two delivers what had arrived.
   */
  void check_silence(RegisterInfo &reg);

  /** Give up the rank silent for the register's bound: mark it unreachable with the engine's mark, count it and say
   * it once at WARNING. */
  void give_up(std::size_t rank, const RegisterInfo &reg, std::chrono::nanoseconds silence);

  /** The interval a batch's next retransmission waits: the measured one doubled once per retransmission so far, never
   * above the register's ceiling. */
  [[nodiscard]] std::chrono::nanoseconds backed_off_interval(const BatchState &batch, const RegisterInfo &reg) const;

  /**
   * Note a register frame of any kind from `sender`, which shows it alive: its rank's silence clock is reset. When
   * the engine's own mark stands on the rank, the mark is cleared (the flag true again, said at INFO).
   * \return true when a mark was cleared
   */
  bool note_alive(net::Position sender);

  /**
   * The rank the batch cannot do without and that is unreachable. When the successes it still needs exceed what its
   * reachable, unanswered ranks can give, the batch fails at once. The message plane would otherwise retransmit to
   * its deadline, the one-sided plane reap every post first. Nothing when the quorum is still possible without the
   * dead ranks.
   */
  [[nodiscard]] std::optional<std::size_t> needs_unreachable(const BatchState &batch) const;

  /** Whether `sender` is the replica the batch posted an unanswered operation to (an ERROR or a mismatch from anyone
   * else is stale). */
  [[nodiscard]] bool posted_to(const BatchState &batch, net::Position sender) const;

  // --- one-sided plane ----------------------------------------------------
  //
  // Every post below goes through the plane's post_* calls, each of which returns the landing slot the operation
  // owns. The completion reaches on_one_sided_completion through the handler the constructor installed, from
  // whichever call drains the backend, and reports that same landing slot back. The batch in use whose record holds
  // the landing slot owns the completion, at the rank that holds it. A landing slot no batch in use holds is a
  // straggler of a batch that ended, which the backend frees.

  /** The rank whose post owns `landing_slot` in `batch`, or std::nullopt. Linear over the ranks, at most
   * MAX_REPLICAS. */
  [[nodiscard]] static std::optional<std::size_t> rank_of_landing_slot(const BatchState &batch,
                                                                       std::uint16_t landing_slot);

  /**
   * Handle a completion of the plane. The handler is installed once at construction and run by the backend's drain,
   * from whichever call dequeued the completion. A completion of a batch's post resolves its rank and may complete the
   * batch. The landing word is harvested for a READ or CAS; the rank is retired on a failure. A completion of no
   * batch in use is a straggler, which the backend frees.
   */
  void on_one_sided_completion(const backends::OneSided::Completion &completion);

  /**
   * Post one 8-byte READ of `reg`'s word at `rank` (self via the loopback QP).
   * \return the landing slot the post owns, to be matched against the one the completion handler reports.
   */
  std::uint16_t post_query(const RegisterInfo &reg, std::size_t rank);

  /** Post one CAS of `reg`'s word at `rank`. \return the landing slot the post owns. \see post_query */
  std::uint16_t post_cas(const RegisterInfo &reg, std::size_t rank, std::uint64_t compare, std::uint64_t swap);

  /** Post one 8-byte WRITE of `value` into `reg`'s word at `rank`. \return the landing slot the post owns. \see
   * post_query */
  std::uint16_t post_write(const RegisterInfo &reg, std::size_t rank, std::uint64_t value);

  backends::Backend *m_backend;  // nullptr in single-node mode
  system::Cluster &m_cluster;
  runtime::Loop &m_loop;
  RoutineTable &m_actions;  // the loop's table
  // The backend's one-sided plane (`Backend::one_sided()`), nullptr on a backend without one and in single-node
  // mode: what the one-sided gate of create() reads. No concrete backend is named.
  backends::OneSided *m_one_sided{nullptr};

  /** The registers by id (the hash of the name, \see registers::register_id). */
  std::unordered_map<std::uint16_t, RegisterInfo> m_registers;

  /** The registers by id, sorted, for the per-message lookups (`handle`, `send_to`): a bisection, where a scan would
   * grow with the registers. */
  std::vector<std::pair<std::uint16_t, RegisterInfo *>> m_register_index;

  /** The register under `reg_id`, or null. */
  [[nodiscard]] RegisterInfo *find_register(std::uint16_t reg_id) noexcept;
  [[nodiscard]] const RegisterInfo *find_register(std::uint16_t reg_id) const noexcept;

  /** Frames naming a register this node never created (a fabricated id, or a peer with another configuration). */
  std::uint64_t m_unknown_register{0};
  std::uint64_t m_stale_replies{0};

  /**
   * Exactly-once guard: one entry per (client, register) pair, created when the pair's first WRITE or CAS is served.
   * A client may hold a batch in flight on several registers at once, so a per-client entry would evict a reply a
   * retransmission on another register still asks for. Keyed by \see reply_key; empty on a CLIENT-role node, which
   * never serves. \see ReplyCache
   */
  std::unordered_map<std::uint32_t, ReplyCache> m_replies;

  /**
   * The table of batch states, one per batch index below MAX_BATCHES_IN_FLIGHT, sized at construction and reused. A
   * state's vectors keep their capacity from one batch to the next, so a settled engine allocates nothing per batch.
   * Measured: a fresh map node and fresh vectors per batch cost the one-sided plane 6 %. A handle's generation
   * carries its batch index in the low BATCH_INDEX_BITS, and so does its op id; a state whose `generation` is 0 is
   * free. The reply intake reads the state at the index the op id names and checks the batch in it is the op id's. A
   * one-sided completion finds its batch by its landing slot with a scan of the states in use.
   */
  std::vector<BatchState> m_batch_states;

  /** The free batch indices. A batch index also names the batch's two timers (\see m_deadlines). */
  std::vector<std::size_t> m_free_batch_indices;

  /** The loop's timers, one deadline and one retransmission cron per batch index, created on first use and re-armed
   * since. */
  std::array<std::optional<async::TimerHandle>, MAX_BATCHES_IN_FLIGHT> m_deadlines;
  std::array<std::optional<async::TimerHandle>, MAX_BATCHES_IN_FLIGHT> m_retransmits;

  /** The round-trip estimator per replica rank, and the engine's own give-up marks, sized at construction. */
  std::vector<RoundTrip> m_round_trips;
  std::vector<bool> m_engine_marks;
  std::uint64_t m_give_ups{0};

  /** Per replica rank: when its last register frame of any kind arrived (zero: never). A register's request older
   * than that frame is answered. */
  std::vector<async::SteadyTime> m_last_frame;

  /** The one-sided retirement per replica rank, the probe cron and its counters. */
  std::vector<bool> m_retired;
  std::optional<async::TimerHandle> m_probe_timer;
  std::uint64_t m_probes_sent{0};
  std::uint64_t m_probes_answered{0};

  /** The batch counter: pre-incremented and shifted above BATCH_INDEX_BITS by begin_batch, so no batch is generation
   * 0. */
  std::uint64_t m_batch_generation{0};

  /** The op id counter: shifted above BATCH_INDEX_BITS by begin_batch with the batch's index in the low bits. The ids
   * a sender issues still increase (the replicas' reply cache orders them). */
  std::uint64_t m_next_op_id{1};

  /** This node's membership role, read off the cluster at construction. */
  system::Role m_local_role{system::Role::MEMBER};

  /** This node's member rank: its position. */
  std::uint16_t m_local_wid{0};

  /** This node's replica rank; empty on a CLIENT, where self() throws. */
  std::optional<std::size_t> m_local_replica;

  /** Next free word of the atomic plane: one word per one-sided register. */
  std::size_t m_next_word{0};

  /** `m_member_to_replica` entry for a member that hosts no replica. */
  static constexpr std::size_t NO_REPLICA = static_cast<std::size_t>(-1);

  // Member rank -> remote, nullptr at the local rank: every node, any role. A RemoteSystem reference is stable for
  // the program's life, because the cluster's remotes are never mutated after discovery (see
  // docs/internal/internals/concurrency.md).
  std::vector<const system::RemoteSystem *> m_member_to_remote;

  // Replica rank -> member rank: the sorted order filtered to Role::MEMBER. Compose with m_member_to_remote
  // (\see replica_remote) to reach the wire.
  std::vector<std::size_t> m_replica_to_member;

  // Member rank -> replica rank, NO_REPLICA for a member that hosts none.
  std::vector<std::size_t> m_member_to_replica;
};

}  // namespace commpass::registers
