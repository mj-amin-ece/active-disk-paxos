#pragma once

#include "runtime/registers/message.h"

#include <chrono>
#include <cstdint>
#include <span>
#include <vector>

/*
 * The register engine's small types (layer 8, runtime): the plane a register lives on, the per-register options,
 * the cap on the cluster's members, and the exactly-once reply cache. A replica keeps one cache per (client,
 * register). The engine (`engine.h`) owns the instances; the facade's `create_register` takes the options.
 */

namespace commpass::registers {

/**
 * The plane a register's operations travel on. `AUTO`, the default, resolves at creation to the one-sided plane
 * when every one of its gates holds, and to the message plane otherwise. The gates: an 8-byte value, a backend with
 * the plane, atomics on the local device and a word left on every replica's advertised plane. The two planes have
 * the same semantics; what differs is the path, and `Register<T>::plane()` says which was taken.
 */
enum class Plane : std::uint8_t {
  AUTO,       ///< the one-sided plane when its gates hold, the message plane otherwise (the default)
  MESSAGE,    ///< request/reply served by the replica's receive loop (every backend)
  ONE_SIDED,  ///< one 8-byte word served by the replica's NIC (RDMA only; creation throws when unsupported)
};

/** The message plane's resend interval ceiling, and the interval before any round trip was measured: the default of
 * `RegisterOptions::retransmit`. */
inline constexpr std::chrono::milliseconds DEFAULT_RETRANSMIT{5};

/** The resend interval's floor: what the measured round trip cannot drive it below. */
inline constexpr std::chrono::microseconds DEFAULT_RETRANSMIT_FLOOR{200};

/**
 * How many retransmit ceilings a replica may stay silent before it is given up: the default of
 * `RegisterOptions::give_up_after`. The engine multiplies the count by the register's `retransmit` ceiling to get a
 * time: 200 ceilings of 5 ms are 1 s. A replica silent for that long is marked unreachable with the engine's own
 * mark, and a batch that cannot do without it fails. A second's worth: a shorter bound is the order of a scheduler's
 * stall on a shared host, and a false give-up with no slack in the quorum ends the protocol.
 */
inline constexpr std::size_t DEFAULT_GIVE_UP_AFTER = 200;

/**
 * The tunables of one register, fixed at creation. `plane` chooses the path of its operations. The three others set
 * the message plane's retransmission and its give-up; the one-sided plane never retransmits and reads none of them.
 * The creation checks the three whatever the plane, and throws `ConfigError` (`register-config`) on a value out of
 * its range.
 */
struct RegisterOptions {
  /** The plane the operations travel on. `AUTO`, the default, takes the one-sided plane when every gate holds and the
   * message plane otherwise. An explicit `ONE_SIDED` makes the creation throw when a gate fails. \see Plane */
  Plane plane = Plane::AUTO;

  /**
   * Message plane: the floor of the resend interval, 200 us by default. The engine measures the interval: the smoothed
   * round trip of the slowest live replica plus four times its variance. That is Jacobson's estimator, fed by replies
   * to requests that were not retransmitted (Karn's rule). The floor is what a short round trip cannot drive the
   * interval below. It is positive and at most `retransmit`: the creation refuses a floor of zero or less, and one
   * above the ceiling, between which the interval could not be clamped.
   */
  std::chrono::microseconds retransmit_floor{DEFAULT_RETRANSMIT_FLOOR};

  /**
   * Message plane: the ceiling of the resend interval, 5 ms by default. It is the interval before the first sample,
   * and the measured interval never exceeds it. The interval doubles at every retransmission of a batch, up to this
   * ceiling. That is Karn's backoff: an unanswered request costs a slow replica a few duplicates, not a storm. The
   * ceiling is also the unit of `give_up_after`, so a longer one delays the give-up as much as the resends. It is
   * positive: the creation refuses a ceiling of zero or less, which the loop could not run the retransmission on.
   */
  std::chrono::milliseconds retransmit{DEFAULT_RETRANSMIT};

  /**
   * Message plane: how many `retransmit` ceilings a replica may stay silent before it is given up, 200 by default
   * (1 s with the default ceiling). Silent means no frame of any kind from it since the first request this register
   * sent it, a first send or a retransmission alike. The silence is counted across batches, and in time: the bound is
   * this many ceilings long however often the engine retransmitted meanwhile. A replica given up is marked unreachable
   * with the engine's mark and the batches are re-evaluated; its first frame takes it back.
   *
   * The clock is the register's: a register gives up only a replica it asked, against its own bound. The clock is
   * read at the engine's events: a batch is issued, a retransmission ticks. The mark needs two such events at least a
   * ceiling apart, so that a stall of this node's own loop is not taken for the replica's. A count too small takes a
   * scheduler's stall for a dead replica. Zero leaves no bound: a replica is given up once two such events, a ceiling
   * apart, find its request unanswered. The bound, the count times the ceiling, is counted in nanoseconds: the
   * creation refuses a product that does not fit.
   */
  std::size_t give_up_after{DEFAULT_GIVE_UP_AFTER};
};

/**
 * The cap on the cluster's members, every node, the CLIENT role included. A writer id is a member rank, and a
 * batch's vote mask is one std::uint64_t with a bit per replica rank. The replica set is a subset of the members, so
 * it fits under the same bound.
 */
inline constexpr std::size_t MAX_REPLICAS = 64;

/** What the replica must do with an incoming primitive request. */
enum class ReplayVerdict : std::uint8_t {
  EXECUTE,  ///< fresh op: execute, cache the reply, send the reply
  REPLAY,   ///< retransmission of the cached op: resend the reply, never re-execute
  DROP,     ///< stale duplicate of an op the client already finished (or op_id 0)
};

/**
 * Exactly-once guard for one client's primitive requests on one register, under one condition the engine enforces:
 * the client has at most one operation in flight per register. `begin_batch` throws `LogicError` (`register-use`) for
 * a second batch on a register with an open one. A batch is one fan-out over one register and the client's op ids
 * come from one counter. With one open batch per register they are monotone on that register and only the newest can
 * still be waited on. One entry per (client, register) then suffices, and a replay is a retransmission of the same op
 * on the same register, nothing else. This is what makes a retransmitted CAS (not idempotent) and a retransmitted
 * WRITE (able to resurrect an overwritten value) safe. Two batches open on one register from one client would not be
 * protected. The entry would hold the newer op id, and a lost reply to the older would be a stale duplicate. That is
 * why the engine refuses the second; a second register pipelines.
 *
 * A READ is never stored: a read executed again returns a fresher snapshot, still a legal one (\see
 * Engine::execute_primitive). Caching it would retire the client's previous WRITE or CAS reply, which a late
 * retransmission may still ask for. After a read (op n+1, not stored) the entry still holds op n, so op n replays
 * and a retransmitted read n+1 executes again.
 */
class ReplyCache {
 private:
  std::uint64_t m_op_id{0};  // 0 = empty: no client op id is 0
  MsgType m_type{MsgType::READ_REPLY};
  std::uint16_t m_reg_id{0};
  std::uint64_t m_detail{0};
  std::vector<std::uint8_t> m_value;

 public:
  /**
   * Decide what the replica does with a request, from its op id and its register against the entry.
   * \param op_id the request's op id.
   * \param reg_id the register the request names.
   * \return DROP for op id 0 or one below the cached op (stale); REPLAY iff both the op id and the register match
   *         the entry; EXECUTE otherwise. The entry is per (client, register), so the register always matches; the
   *         check keeps it as a guard.
   */
  [[nodiscard]] ReplayVerdict check(std::uint64_t op_id, std::uint16_t reg_id) const;

  /** Record the reply of the op just executed on `reg_id` (overwrites the entry). */
  void store(std::uint64_t op_id, std::uint16_t reg_id, MsgType type, std::uint64_t detail,
             std::span<const std::uint8_t> value);

  [[nodiscard]] std::uint64_t op_id() const { return m_op_id; }

  [[nodiscard]] std::uint16_t reg_id() const { return m_reg_id; }

  [[nodiscard]] MsgType type() const { return m_type; }

  [[nodiscard]] std::uint64_t detail() const { return m_detail; }

  /** The cached reply's body: the bytes a CAS observed; empty for a WRITE_ACK. */
  [[nodiscard]] std::span<const std::uint8_t> value() const { return m_value; }
};

}  // namespace commpass::registers
