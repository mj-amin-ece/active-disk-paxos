#pragma once

#include "runtime/registers/engine.h"
#include "utils/error.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

/*
 * The register handle and its batch (layer 8, runtime): what `Commpass::create_register<T>` returns, typed over
 * the value, and the fan-out it opens (queued operations, one await, the results). Each call is forwarded to the
 * engine with the batch's generation. The one-replica conveniences (`read`, `write`, `cas`) are a batch of one.
 */

namespace commpass::registers {

template<typename T>
class Register;

/**
 * One fan-out over a register: at most one operation per rank, then exactly one await.
 *
 * The operations are queued, not issued: nothing reaches the wire (and no one-sided post is made) until an await.
 * That is what makes a quorum round a single pipelined fan-out instead of one round trip per replica. Several
 * batches may be in flight at once, each a state machine of the instance's loop. The loop completes it with the
 * replies, the one-sided completions, the retransmissions and the deadline it delivers. The handle's destructor
 * ends the batch. A batch destroyed before its await is abandoned; one destroyed while it waits stops waiting. On
 * either plane the engine stops counting the answers. A one-sided post still in flight is left in flight, and the
 * drain that later dequeues its completion recognises an operation nobody owns and frees its landing slot.
 *
 * A handle carries the generation its begin_batch handed out and presents it on every call. A stale handle (moved
 * from, or outliving its batch) therefore throws instead of operating on another batch. That other batch could be
 * one over a different register whose value_size does not match this T: a mis-sized read of the results, not a
 * failed operation. The rule:
 *
 *   - read / write / cas / await / await_async: the batch must still be open (not yet completed) and be this
 *     handle's own; anything else throws;
 *   - ok / value: this handle's batch, open or completed; the results live as long as the handle does;
 *   - a moved-from handle throws on everything, results included.
 *
 * \tparam T the register's value type. \see Register
 */
template<typename T>
class Batch {
 private:
  Engine *m_engine;

  /** This batch's identity at the engine; 0 once moved from (never issued). */
  std::uint64_t m_generation;

  Batch(Engine &engine, std::uint64_t generation) : m_engine(&engine), m_generation(generation) {}
  friend class Register<T>;

 public:
  Batch(const Batch &) = delete;
  Batch &operator=(const Batch &) = delete;

  /** The moved-from handle is inert: its generation becomes 0, which the engine never issues, so every call on it
   * throws and its destructor forgets nothing. */
  Batch(Batch &&other) noexcept : m_engine(other.m_engine), m_generation(other.m_generation) {
    other.m_generation = 0;  // the engine issues no generation 0: the source is inert
  }

  Batch &operator=(Batch &&) = delete;

  /** Ends the batch: its results go, its answers stop counting (\see Engine::end_batch). */
  ~Batch() {
    m_engine->end_batch(m_generation);  // a no-op for a moved-from handle's 0
  }

  /**
   * Queue a read of one replica.
   * \param rank the replica rank, below Register::replicas().
   * \throws `LogicError` (`batch-state`) when this handle is stale (\see Batch), when the rank is out of range, or
   *         when this rank already carries an operation.
   */
  void read(std::size_t rank) { m_engine->batch_read(m_generation, rank); }

  /**
   * Queue an unconditional overwrite of one replica.
   * \param rank the replica rank, below Register::replicas().
   * \param value the bytes to install.
   * \throws `LogicError` (`batch-state`) when this handle is stale, when the rank is out of range, or when this
   *         rank already carries an operation (\see read).
   */
  void write(std::size_t rank, const T &value) { m_engine->batch_write(m_generation, rank, &value); }

  /**
   * Queue a compare-and-swap on one replica: install `desired` iff that replica currently holds `expected`. This is
   * a local primitive on one replica's bytes, not a register-wide RMW. The compare is representation equality,
   * every byte of `expected` against every byte of the slot, which is why T must have unique object
   * representations (\see Register).
   * \param rank the replica rank, below Register::replicas().
   * \param expected the compare operand.
   * \param desired the swap operand.
   * \throws `LogicError` (`batch-state`) when this handle is stale, when the rank is out of range, or when this
   *         rank already carries an operation (\see read).
   */
  void cas(std::size_t rank, const T &expected, const T &desired) {
    static_assert(sizeof(T) <= MAX_VALUE_SIZE / 2,
                  "register cas carries expected||desired in one packet: values cap at 512 bytes");
    m_engine->batch_cas(m_generation, rank, &expected, &desired);
  }

  /**
   * Issue the batch and block until `successes` of its operations succeeded. The batch is finished when this
   * returns; the results stay readable.
   *
   * \param successes how many operations must succeed: `Register::replicas()` for all of them, or the majority a
   *        quorum algorithm wants.
   * \return true once `successes` ops succeeded. Without a deadline this can only be true (or a throw).
   * \throws `LogicError` (`batch-state`) when this handle is stale (\see Batch), when the batch was already awaited,
   *         or when `successes` exceeds the operations queued.
   * \throws `LogicError` (`reentrant-step`) when called from inside a routine, a timer body or a posted task (use
   *         await_async there).
   * \throws `ConfigError` (`register-mismatch`) when a replica holds another register under this id.
   * \throws `EnvironmentError` (`peer-unreachable`) when a replica the batch cannot do without is marked
   *         unreachable, or on the one-sided plane when every post completed but fewer than `successes` succeeded
   *         (dead replicas).
   */
  bool await(std::size_t successes) { return m_engine->batch_await(m_generation, successes, std::nullopt); }

  /**
   * Deadline-bounded await.
   *
   * The deadline bounds the call, on both planes: this returns the moment the quorum is in and the moment the
   * deadline expires, whichever comes first. A one-sided batch may return with RDMA posts still in flight. A
   * completion names its landing slot, which the engine matches against the batches in use. An operation left
   * behind is therefore recognised as nobody's and its slot freed by a later drain, rather than being read as the
   * next batch's result.
   *
   * \param successes how many operations must succeed.
   * \param timeout the deadline.
   * \return true once `successes` ops succeeded; false iff the deadline hit before that many did.
   * \throws `LogicError` (`batch-state`) when this handle is stale, and the rest as await(std::size_t).
   */
  bool await(std::size_t successes, std::chrono::milliseconds timeout) {
    return m_engine->batch_await(m_generation, successes, timeout);
  }

  /**
   * Issue the batch and return at once: the asynchronous await. `on_complete(true)` runs on the loop thread at the
   * `successes`-th success. `on_complete(false)` runs at the deadline (when given), when a replica refused the
   * register, or on the one-sided plane when every post resolved short of `successes`. This is the one form usable
   * from inside a routine, a timer body or a posted task. A blocking await there enters the loop's step again and
   * throws `LogicError` (`reentrant-step`). The results are readable from the callback and after it, as long as this
   * handle lives; the callback may destroy it.
   *
   * \param successes how many operations must succeed.
   * \param on_complete the completion callback.
   * \param timeout the deadline, or none.
   * \throws `LogicError` (`batch-state`) when this handle is stale (\see Batch), when the batch was already awaited,
   *         or when `successes` exceeds the operations queued.
   */
  void await_async(std::size_t successes, std::function<void(bool)> on_complete,
                   std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    m_engine->batch_await_async(m_generation, successes, std::move(on_complete), timeout);
  }

  /**
   * Whether the operation queued at `rank` succeeded. A false is a replica that did not answer in time, never a
   * failed compare: a cas that did not swap still succeeds and reports what it saw.
   * \param rank the replica rank, below Register::replicas().
   * \return true when that rank's operation succeeded.
   * \throws `LogicError` (`batch-state`) when this handle is stale (\see Batch) or the rank is out of range.
   */
  [[nodiscard]] bool ok(std::size_t rank) const { return m_engine->succeeded(m_generation, rank); }

  /**
   * READ: the bytes read; CAS: the bytes observed before any swap (equal to `expected` iff the swap happened).
   * Meaningless unless ok(rank).
   * \param rank the replica rank, below Register::replicas().
   * \return that rank's result.
   * \throws `LogicError` (`batch-state`) when this handle is stale (\see Batch) or the rank is out of range.
   */
  [[nodiscard]] T value(std::size_t rank) const {
    T out{};
    m_engine->batch_value(m_generation, rank, &out);
    return out;
  }
};

/**
 * Handle to one replicated raw register created with Commpass::create_register<T>: an array of independent
 * per-replica slots and the three primitives that act on one of them.
 *
 * There is no consistency promise here. A read returns the bytes of one replica; a write overwrites them; a cas
 * swaps them. The replicas can and will disagree. Turning these into a linearizable register is the caller's job:
 * run a quorum algorithm over batch(); the ABD reference implementation lives in `examples/protocols/abd_core.h`.
 *
 * What the engine does promise: every operation is exactly-once (a retransmission is replayed from the replica's
 * cache, never executed again), and a `rank` addresses the same replica on every node. Ranks are the cluster-wide (IP,
 * port) order filtered to MEMBER-role nodes; a CLIENT hosts no rank, though it issues operations like anyone else.
 * Ranks are positions filtered by role, so they agree on every node that was given the same peer list; the
 * registers pair by the hash of their name.
 *
 * Copyable and cheap; all operations follow the engine's threading contract (\see Engine). Every register of a
 * Commpass instance shares its engine, which holds up to Engine::MAX_BATCHES_IN_FLIGHT batches open at once, over
 * any of its registers and through any handle. The constructor checks sizeof(T) == value_size, which is what makes
 * that sharing safe. A Batch can only ever reach the batch its own Register opened (\see Batch), and that
 * register's value_size is this T's size.
 *
 * \tparam T the value type: trivially copyable, default-constructible, at most MAX_VALUE_SIZE bytes, and with
 *         unique object representations (no padding bits). The cas is representation equality: the replica compares
 *         all sizeof(T) bytes, the NIC the whole word. A padded T would make two equal values compare unequal on
 *         whatever the padding happened to hold.
 */
template<typename T>
class Register {
  static_assert(std::is_trivially_copyable_v<T>, "register values travel as raw bytes");
  static_assert(sizeof(T) <= MAX_VALUE_SIZE, "register value too large");
  static_assert(std::is_default_constructible_v<T>,
                "register values must be default-constructible (read() constructs the out value)");
  static_assert(std::has_unique_object_representations_v<T>,
                "register cas compares object representations: T must have no padding bits (pack it, or reorder the "
                "members) so that equal values are byte-equal");

 private:
  Engine *m_engine;
  std::uint16_t m_id;

 public:
  /**
   * Make a handle to the register `id` of `engine`, and check that T has the register's value size.
   * \param engine the owning register engine.
   * \param id the register id returned by Engine::create.
   * \throws `LogicError` (`register-use`) when `id` names no register, or when T is not the size the register was
   *         created with. The engine copies value_size bytes in and out of every result slot. A mis-sized handle
   *         would over-read the batch's results (T larger) or leave half the value behind (T smaller): silent
   *         corruption rather than a failed operation.
   */
  Register(Engine &engine, std::uint16_t id) : m_engine(&engine), m_id(id) {
    if (sizeof(T) != engine.value_size(id)) {
      throw LogicError(ErrorCode::REGISTER_USE, "register handle type size mismatch");
    }
  }

  /** \return the number of replicas: the cluster's MEMBER-role nodes. Ranks are [0, this); a CLIENT-role node hosts
   *  no rank of its own. */
  [[nodiscard]] std::size_t replicas() const { return m_engine->replicas(); }

  /** The plane this register was resolved to at creation (MESSAGE or ONE_SIDED; AUTO is what the options asked, never
   * what a register is). */
  [[nodiscard]] Plane plane() const { return m_engine->plane_of(m_id); }

  /**
   * This node's replica rank (a valid `rank` argument).
   * \throws `LogicError` (`register-use`) when this is a CLIENT-role node, which hosts no slot ("this node is not a
   *         replica"). Use wid() for the identity every node has.
   */
  [[nodiscard]] std::size_t self() const { return m_engine->self(); }

  /**
   * This node's writer id: its position in the cluster-wide (IP, port) sort over all members, any role. Defined on
   * every node, CLIENTs included, and unique cluster-wide: what an algorithm should mint tags from. Not a `rank`
   * argument: ranks are replica indices.
   */
  [[nodiscard]] std::uint16_t wid() const { return m_engine->wid(); }

  /**
   * Open a fan-out over this register.
   * \return the batch, stamped with the generation the engine issued: the only handle that can drive it. Several
   *         may be open at once, up to Engine::MAX_BATCHES_IN_FLIGHT, one per register.
   * \throws `LogicError` (`batch-state`) when that many are already open.
   * \throws `LogicError` (`register-use`) when a batch is already open on this register (a second register
   *         pipelines).
   */
  [[nodiscard]] Batch<T> batch() { return Batch<T>(*m_engine, m_engine->begin_batch(m_id)); }

  /**
   * Read one replica, blocking until it answers.
   * \param rank the replica rank, below replicas().
   * \return that replica's bytes.
   */
  [[nodiscard]] T read(std::size_t rank) {
    auto round = batch();
    round.read(rank);
    (void) round.await(1);
    return round.value(rank);
  }

  /**
   * Deadline-bounded single-replica read.
   * \param rank the replica rank, below replicas().
   * \param timeout the deadline.
   * \return that replica's bytes, or std::nullopt when the deadline expired first: a deadline, never a rejection,
   *         since the replica has no way to refuse a read.
   */
  [[nodiscard]] std::optional<T> read(std::size_t rank, std::chrono::milliseconds timeout) {
    auto round = batch();
    round.read(rank);
    if (!round.await(1, timeout)) {
      return std::nullopt;
    }
    return round.value(rank);
  }

  /**
   * Overwrite one replica, blocking until it acknowledges.
   * \param rank the replica rank, below replicas().
   * \param value the bytes to install.
   */
  void write(std::size_t rank, const T &value) {
    auto round = batch();
    round.write(rank, value);
    (void) round.await(1);
  }

  /**
   * Deadline-bounded single-replica write.
   * \param rank the replica rank, below replicas().
   * \param value the bytes to install.
   * \param timeout the deadline.
   * \return false iff the deadline expired first (a deadline, never a refusal).
   */
  bool write(std::size_t rank, const T &value, std::chrono::milliseconds timeout) {
    auto round = batch();
    round.write(rank, value);
    return round.await(1, timeout);
  }

  /**
   * Compare-and-swap one replica, blocking until it answers. The compare is representation equality: byte for byte
   * (\see Batch::cas).
   * \param rank the replica rank, below replicas().
   * \param expected the compare operand.
   * \param desired the swap operand.
   * \return the bytes observed at the replica (== `expected` iff it swapped).
   */
  [[nodiscard]] T cas(std::size_t rank, const T &expected, const T &desired) {
    auto round = batch();
    round.cas(rank, expected, desired);
    (void) round.await(1);
    return round.value(rank);
  }

  /**
   * Deadline-bounded single-replica compare-and-swap (representation equality, \see Batch::cas).
   * \param rank the replica rank, below replicas().
   * \param expected the compare operand.
   * \param desired the swap operand.
   * \param timeout the deadline.
   * \return the observed bytes, or std::nullopt iff the deadline expired first. A failed compare is not a nullopt:
   *         it returns the bytes that were there instead.
   */
  [[nodiscard]] std::optional<T> cas(std::size_t rank, const T &expected, const T &desired,
                                     std::chrono::milliseconds timeout) {
    auto round = batch();
    round.cas(rank, expected, desired);
    if (!round.await(1, timeout)) {
      return std::nullopt;
    }
    return round.value(rank);
  }
};

}  // namespace commpass::registers
