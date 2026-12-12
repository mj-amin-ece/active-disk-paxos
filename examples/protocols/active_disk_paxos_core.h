#pragma once

#include "commpass.h"
#include "runtime/registers/register.h"
#include "runtime/registers/tag.h"
#include "utils/policy.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

/*
 * Active Disk Paxos (ADP) as a linearizable read/write register on commpass, by Chockler and Malkhi, "Active Disk
 * Paxos with infinitely many processes", 2005.
 *
 * The file builds the three layers of the paper:
 *
 * - A ranked register on one disk. The disk is the slot of one replica, and a compare-and-swap loop on it emulates
 *   the read-modify-write of the disk (Figure 3).
 * - The fault-tolerant ranked register: rr-read and rr-write on every replica, waiting for a majority (Figure 4).
 * - The atomic register: pick a rank, rr-read, apply the operation, rr-write; on an abort, retry higher (Figure 2).
 *
 * Where it differs from the paper:
 *
 * - Each slot keeps only the latest value and its tag, not the whole list of operations. The tag stops a retried
 *   write from being applied twice.
 * - A random backoff, that grows with each abort, replaces the leader oracle.
 * - A fast read, off by default in the atomic register, returns in one round trip when a majority agrees on one write
 *   rank. The benchmark turns it on per run.
 *
 * Used in `examples/adp_ycsb.cpp`; tested in `examples/protocols/tests/active_disk_paxos_test.cpp`.
 */

namespace active_disk_paxos {

using commpass::registers::Tag;

/**
 * The slot of one replica: the read-modify-write object x of Fig. 3, plus the tag of the value. Both ranks and the tag
 * are the raw bits of a `Tag` (sequence number, writer id), so they compare as integers and are unique per writer.
 * Packed: the compare-and-swap compares the whole slot, and a padding byte would make two equal slots differ.
 */
template<typename T>
struct __attribute__((packed)) Slot {
  std::uint64_t read_rank{0};   ///< x.rR: the highest rank an rr-read was invoked with
  std::uint64_t write_rank{0};  ///< x.wR: the highest rank an rr-write was invoked with
  std::uint64_t value_tag{0};   ///< the tag of the write whose value this is (0: the initial value)
  T value{};                    ///< x.val: the register value
};

/** What one replica's rr-write came to: a commit, an abort, or nothing known yet (the slot moved under the swap). */
enum class Verdict : std::uint8_t { ACK, NACK, RETRY };

/** The state an rr-write installs: the value and the tag of the write that produced it. */
template<typename T>
struct State {
  std::uint64_t tag{0};
  T value{};
};

namespace rules {

/** Fig. 3 `rmw-read(r)`: the slot after the procedure ran. The read rank rises to `rank`; nothing else changes. */
template<typename T>
[[nodiscard]] constexpr Slot<T> after_read(Slot<T> slot, std::uint64_t rank) {
  slot.read_rank = std::max(slot.read_rank, rank);
  return slot;
}

/** Fig. 3 `rmw-write(r, v)`: whether the procedure acknowledges, `x.rR <= r` and `x.wR < r`. */
template<typename T>
[[nodiscard]] constexpr bool write_allowed(const Slot<T> &slot, std::uint64_t rank) {
  return slot.read_rank <= rank && slot.write_rank < rank;
}

/** Fig. 3 `rmw-write(r, v)` when it acknowledges: the write rank becomes `rank` and the value the state. */
template<typename T>
[[nodiscard]] constexpr Slot<T> after_write(Slot<T> slot, std::uint64_t rank, const State<T> &state) {
  slot.write_rank = rank;
  slot.value_tag = state.tag;
  slot.value = state.value;
  return slot;
}

/**
 * Whether an observed slot already answers an rr-read of `rank`. It does once its read rank is at or past `rank`: the
 * procedure would then change nothing, and returns the observed write rank and value.
 */
template<typename T>
[[nodiscard]] constexpr bool read_answered(const Slot<T> &observed, std::uint64_t rank) {
  return observed.read_rank >= rank;
}

/**
 * The verdict of an rr-write of `rank` on a replica whose slot was observed as `observed`. The ranks of a slot only
 * grow, so a refusal seen once is final. A write rank equal to `rank` is this writer's own write: ranks are unique, so
 * nobody else writes with it, and it landed. Anything else may still be swapped in.
 */
template<typename T>
[[nodiscard]] constexpr Verdict write_verdict(const Slot<T> &observed, std::uint64_t rank) {
  if (observed.write_rank == rank) {
    return Verdict::ACK;
  }
  if (!write_allowed(observed, rank)) {
    return Verdict::NACK;
  }
  return Verdict::RETRY;
}

/**
 * Fig. 2 `APPLY` for a read/write register. A read leaves the state as it is. A write installs its value under its tag,
 * unless the state already holds that tag or a newer one. Then either the write was applied already, or a later write
 * overwrote it: in both cases it is part of the history.
 */
template<typename T>
[[nodiscard]] constexpr State<T> apply(const State<T> &state, bool is_write, std::uint64_t tag, const T &value) {
  if (!is_write || state.tag >= tag) {
    return state;
  }
  return State<T>{tag, value};
}

/** The quorum of Fig. 4 over `replicas` replicas: the majority, n / 2 + 1 in integers. */
[[nodiscard]] constexpr std::size_t quorum(std::size_t replicas) {
  return (replicas / 2) + 1;
}

}  // namespace rules

/** Whether two slots are the same bytes: what the compare-and-swap compares. */
template<typename T>
[[nodiscard]] bool same_bytes(const Slot<T> &left, const Slot<T> &right) {
  return std::memcmp(&left, &right, sizeof(Slot<T>)) == 0;
}

/**
 * What a handle keeps from one operation to the next, so that every operation draws fresh numbers. That is the last
 * rank it chose, the highest rank counter it has seen on any slot, and the sequence number of its last write tag.
 */
struct Floors {
  std::uint64_t rank_counter{0};
  std::uint64_t seen_rank_counter{0};
  std::uint64_t tag_seq{0};
};

/** One compare-and-swap of a round: the replica, the slot it is expected to hold, the slot to install. */
template<typename T>
struct Request {
  std::size_t replica{0};
  Slot<T> expected{};
  Slot<T> desired{};
};

/**
 * One operation of the register, as a state machine without a network. The driver asks for the requests of a round,
 * issues them, feeds back each answer that arrived, then closes the round. A round never needs every replica: it waits
 * for the answers the majority still lacks.
 *
 * - `SURVEY`, the fast read's first round: a replica is done once it answered; a majority agreeing ends the read.
 * - `RANKED_READ`, Fig. 4 rr-read: a replica is done once its read rank reaches the attempt's rank.
 * - `RANKED_WRITE`, Fig. 4 rr-write: a replica is done once it acknowledged or refused; one refusal aborts.
 * - `COMMITTED` and `ABORTED` end an attempt. After an abort, `begin_attempt` starts the next one with a higher rank.
 *
 * An attempt whose rr-read reveals a higher rank is doomed: that replica refuses its rr-write. The attempt then ends
 * at once, without sending the write round. A slot is settled when its read rank equals its write rank: the operation
 * that chose that rank reached its rr-write there, so it reads no more. When every higher rank the attempt saw sits on
 * a settled slot, nobody is starting a competing operation, and this handle only knew an old rank. The attempt then
 * refreshes: it starts again at once with a rank above the one it saw, without the backoff an abort pays. A slot whose
 * write rank is above its read rank also belongs to a finished rr-write, but counts as unsettled. The rule is a
 * heuristic, and that case only costs a backoff. A refresh is an abort and an immediate retry, so it is always safe;
 * `MAX_REFRESHES` bounds it per operation.
 *
 * An attempt that follows a backoff chose its rank from a view one backoff old. A competitor that kept operating on
 * the key meanwhile has moved its ranks past it, so the attempt is doomed before it duels anyone. Backing off again
 * would starve it for as long as the competitor keeps the key busy. The first doomed round after a backoff therefore
 * catches up: the attempt restarts at once, `CATCH_UP_MARGIN` counters above the highest rank it saw. That is above
 * the rank a competitor that has not seen it yet chooses next. One catch-up per backoff, outside `MAX_REFRESHES`.
 */
template<typename T>
class Operation {
 public:
  /** Where the attempt stands. */
  enum class Phase : std::uint8_t { SURVEY, RANKED_READ, RANKED_WRITE, COMMITTED, ABORTED };

  /** The most refreshes of one operation; past them, a doomed attempt aborts and backs off. */
  static constexpr std::uint64_t MAX_REFRESHES = 4;

  /** How far above the highest rank counter it saw a catch-up chooses: past a competitor's next choice too. */
  static constexpr std::uint64_t CATCH_UP_MARGIN = 2;

  /**
   * A read (`is_write` false) or a write of `value`, over `known.size()` replicas, under writer id `wid`. `known` holds
   * the last slot seen at each replica and seeds the swaps; `floors` keeps the handle's numbers. Both outlive the
   * operation. A read with `fast_read` starts with the survey; anything else starts its first attempt at once.
   */
  Operation(bool is_write, const T &value, std::uint16_t wid, std::vector<Slot<T>> &known, Floors &floors,
            bool fast_read = false)
      : m_is_write(is_write), m_value(value), m_wid(wid), m_known(known), m_floors(floors),
        m_quorum(rules::quorum(known.size())) {
    m_in_flight.assign(m_known.size(), false);
    if (fast_read && !is_write) {
      m_phase = Phase::SURVEY;
      m_done.assign(m_known.size(), false);
      return;
    }
    begin_attempt();
  }

  /**
   * Start an attempt with a rank `margin` counters above every rank this handle chose or saw. An attempt started after
   * an abort follows a backoff, and may catch up once (\see Operation).
   */
  void begin_attempt(std::uint64_t margin = 1) {
    m_after_backoff = m_phase == Phase::ABORTED;
    const std::uint64_t counter = std::max(m_floors.rank_counter, m_floors.seen_rank_counter) + margin;
    m_floors.rank_counter = counter;
    m_rank = Tag::make(counter, m_wid).raw;
    m_phase = Phase::RANKED_READ;
    m_done.assign(m_known.size(), false);
    m_in_flight.assign(m_known.size(), false);
    m_done_count = 0;
    m_refused = false;
    m_best_write_rank = 0;
    m_best = State<T>{};
    m_answered_any = false;
    m_max_tag_seq = 0;
    ++m_attempts;
  }

  /** The swaps of the next round: one per replica that is not done. They are in flight until answered. */
  [[nodiscard]] std::vector<Request<T>> round() {
    std::vector<Request<T>> requests;
    for (std::size_t replica = 0; replica < m_known.size(); ++replica) {
      if (m_done[replica]) {
        continue;
      }
      const Slot<T> &seed = m_known[replica];
      requests.push_back(Request<T>{replica, seed, desired_slot(seed)});
      m_in_flight[replica] = true;
    }
    return requests;
  }

  /** How many answers the round must wait for: what the majority still lacks. */
  [[nodiscard]] std::size_t needed() const { return m_quorum - m_done_count; }

  /**
   * One answer of the round: the slot `replica` held before the swap. The swap happened iff it equals the slot the
   * round expected, which is still `known[replica]`.
   */
  void answer(std::size_t replica, const Slot<T> &observed) {
    m_in_flight[replica] = false;
    const Slot<T> expected = m_known[replica];
    note_ranks(observed);
    const bool swapped = same_bytes(observed, expected);
    if (m_phase == Phase::SURVEY) {
      answer_survey(replica, observed);
    } else if (m_phase == Phase::RANKED_READ) {
      answer_read(replica, observed, expected, swapped);
    } else if (m_phase == Phase::RANKED_WRITE) {
      answer_write(replica, observed, expected, swapped);
    }
  }

  /**
   * Close a round. A survey whose majority agrees ends the read, and one that disagrees starts the first attempt.
   * The rr-read moves on to the rr-write once a majority answered. The rr-write ends the attempt once it is decided.
   */
  void end_round() {
    if (m_phase == Phase::RANKED_READ && doomed()) {
      if (m_after_backoff) {
        ++m_catch_ups;
        begin_attempt(CATCH_UP_MARGIN);
      } else if (settled_competition() && m_refreshes < MAX_REFRESHES) {
        ++m_refreshes;
        begin_attempt();
      } else {
        m_phase = Phase::ABORTED;
      }
      return;
    }

    if (m_phase == Phase::SURVEY && m_done_count >= m_quorum) {
      if (m_survey_agrees) {
        m_target = m_best;
        m_phase = Phase::COMMITTED;
        m_fast = true;
      } else {
        begin_attempt();
      }
      return;
    }

    if (m_phase == Phase::RANKED_READ && m_done_count >= m_quorum) {
      enter_write();
      return;
    }

    if (m_phase == Phase::RANKED_WRITE) {
      if (m_refused) {
        m_phase = Phase::ABORTED;
      } else if (m_done_count >= m_quorum) {
        predict_landed();
        m_phase = Phase::COMMITTED;
      }
    }
  }

  /** Where the attempt stands. */
  [[nodiscard]] Phase phase() const { return m_phase; }

  /** The state the attempt writes, once it reached rr-write: the value a committed read returns. */
  [[nodiscard]] const State<T> &target() const { return m_target; }

  /** The rank of the current attempt. */
  [[nodiscard]] std::uint64_t rank() const { return m_rank; }

  /** The tag of a write, once its first rr-read chose it (0 before, and for a read). */
  [[nodiscard]] std::uint64_t write_tag() const { return m_tag; }

  /** The attempts started so far: 1 plus the aborts, the refreshes and the catch-ups. */
  [[nodiscard]] std::uint64_t attempts() const { return m_attempts; }

  /** Whether this operation is a write. */
  [[nodiscard]] bool is_write() const { return m_is_write; }

  /** Whether this read ended on its survey, in one round trip. */
  [[nodiscard]] bool fast() const { return m_fast; }

  /** The attempts that restarted at once: the refreshes past a settled slot and the catch-ups after a backoff. */
  [[nodiscard]] std::uint64_t refreshes() const { return m_refreshes + m_catch_ups; }

  /** Of those, the catch-ups after a backoff. */
  [[nodiscard]] std::uint64_t catch_ups() const { return m_catch_ups; }

 private:
  /** Whether a known slot shows a rank above the attempt's: that replica refuses its rr-write whenever it answers. */
  [[nodiscard]] bool doomed() const {
    return std::ranges::any_of(
        m_known, [this](const Slot<T> &slot) { return slot.read_rank > m_rank || slot.write_rank > m_rank; });
  }

  /** Whether every slot that dooms the attempt is settled: the operation of its higher rank is over. */
  [[nodiscard]] bool settled_competition() const {
    return std::ranges::all_of(m_known, [this](const Slot<T> &slot) {
      const bool higher = slot.read_rank > m_rank || slot.write_rank > m_rank;
      return !higher || slot.read_rank == slot.write_rank;
    });
  }

  /**
   * The seed of a replica whose swap of the last round is still unanswered: the slot that swap installs if it lands.
   * The round closed at the majority, so the slowest replica's answer is never read, and its seed would go stale. A
   * seed is only a guess: a wrong one costs a failed compare, which returns the slot. The prediction only raises a
   * rank to this attempt's own, so it never fakes a refusal.
   */
  void predict_landed() {
    for (std::size_t replica = 0; replica < m_known.size(); ++replica) {
      if (m_in_flight[replica]) {
        m_known[replica] = desired_slot(m_known[replica]);
        m_in_flight[replica] = false;
      }
    }
  }

  /**
   * The slot a request installs over `seed`. A survey installs the seed itself: the compare changes nothing and
   * returns the slot as it is. rr-read raises the read rank; rr-write writes the target.
   */
  [[nodiscard]] Slot<T> desired_slot(const Slot<T> &seed) const {
    switch (m_phase) {
      case Phase::SURVEY: return seed;
      case Phase::RANKED_READ: return rules::after_read(seed, m_rank);
      case Phase::RANKED_WRITE:
      case Phase::COMMITTED:
      case Phase::ABORTED: break;
    }
    return rules::after_write(seed, m_rank, m_target);
  }

  /** The survey at one replica: it answered with its slot. The read is fast iff every answer has one write rank. */
  void answer_survey(std::size_t replica, const Slot<T> &observed) {
    m_known[replica] = observed;
    if (m_answered_any && observed.write_rank != m_best_write_rank) {
      m_survey_agrees = false;
    }
    m_done[replica] = true;
    ++m_done_count;
    if (!m_answered_any || observed.write_rank > m_best_write_rank) {
      m_best_write_rank = observed.write_rank;
      m_best = State<T>{observed.value_tag, observed.value};
      m_answered_any = true;
    }
  }

  /** Keep the highest rank counter seen on any slot: the next attempt chooses above it. */
  void note_ranks(const Slot<T> &observed) {
    const std::uint64_t highest = std::max(Tag{observed.read_rank}.seq(), Tag{observed.write_rank}.seq());
    m_floors.seen_rank_counter = std::max(m_floors.seen_rank_counter, highest);
  }

  /** rr-read at one replica: done when the swap raised its read rank, or when the rank was already at or past ours. */
  void answer_read(std::size_t replica, const Slot<T> &observed, const Slot<T> &expected, bool swapped) {
    if (swapped) {
      m_known[replica] = rules::after_read(expected, m_rank);
    } else {
      m_known[replica] = observed;  // the slot moved: retry the swap from what it holds now
      if (!rules::read_answered(observed, m_rank)) {
        return;
      }
    }
    mark_read_done(replica, m_known[replica]);
  }

  /** Count one replica's rr-read answer and keep the pair of the highest write rank (Fig. 4). */
  void mark_read_done(std::size_t replica, const Slot<T> &slot) {
    m_done[replica] = true;
    ++m_done_count;
    if (!m_answered_any || slot.write_rank > m_best_write_rank) {
      m_best_write_rank = slot.write_rank;
      m_best = State<T>{slot.value_tag, slot.value};
      m_answered_any = true;
    }
    m_max_tag_seq = std::max(m_max_tag_seq, Tag{slot.value_tag}.seq());
  }

  /** rr-write at one replica: a swap acknowledges; otherwise the observed slot decides, or the swap retries. */
  void answer_write(std::size_t replica, const Slot<T> &observed, const Slot<T> &expected, bool swapped) {
    if (swapped) {
      m_known[replica] = rules::after_write(expected, m_rank, m_target);
      mark_write_done(replica);
      return;
    }

    m_known[replica] = observed;
    switch (rules::write_verdict(observed, m_rank)) {
      case Verdict::ACK: mark_write_done(replica); return;
      case Verdict::NACK:
        mark_write_done(replica);
        m_refused = true;
        return;
      case Verdict::RETRY: return;
    }
  }

  /** Count one replica's rr-write answer. */
  void mark_write_done(std::size_t replica) {
    m_done[replica] = true;
    ++m_done_count;
  }

  /**
   * From rr-read to rr-write: apply the operation to the state the majority returned (Fig. 2). A write picks its tag
   * here, on its first attempt only, one past every tag seen and past its own last tag. No known slot refuses the
   * rank: `end_round` ended a doomed attempt before, and the prediction raises a rank no higher than the attempt's.
   */
  void enter_write() {
    predict_landed();
    if (m_is_write && m_tag == 0) {
      const std::uint64_t seq = std::max(m_floors.tag_seq, m_max_tag_seq) + 1;
      m_floors.tag_seq = seq;
      m_tag = Tag::make(seq, m_wid).raw;
    }
    m_target = rules::apply(m_best, m_is_write, m_tag, m_value);

    m_phase = Phase::RANKED_WRITE;
    m_done.assign(m_known.size(), false);
    m_done_count = 0;
    assert(!doomed() && "a doomed attempt ended before its rr-write");
  }

  bool m_is_write;
  T m_value;
  std::uint16_t m_wid;
  std::vector<Slot<T>> &m_known;
  Floors &m_floors;
  std::size_t m_quorum;

  std::uint64_t m_rank{0};
  std::uint64_t m_tag{0};
  std::uint64_t m_attempts{0};
  Phase m_phase{Phase::RANKED_READ};
  std::vector<bool> m_done;
  std::vector<bool> m_in_flight;
  std::size_t m_done_count{0};
  bool m_refused{false};

  std::uint64_t m_best_write_rank{0};
  State<T> m_best{};
  bool m_answered_any{false};
  std::uint64_t m_max_tag_seq{0};
  State<T> m_target{};
  bool m_survey_agrees{true};
  bool m_fast{false};
  std::uint64_t m_refreshes{0};
  std::uint64_t m_catch_ups{0};
  bool m_after_backoff{false};
};

/** The window of the first retry after an abort: about one round trip of a datacenter LAN. */
inline constexpr std::chrono::microseconds DEFAULT_BACKOFF_BASE{20};

/** The widest window of a retry, whatever the aborts of the operation. */
inline constexpr std::chrono::microseconds DEFAULT_BACKOFF_CAP{2000};

/** The share of its running average of aborts per operation that a register keeps after each operation. */
inline constexpr double ABORT_RATE_KEPT{0.9};

/** The share that each operation's own abort count takes in that running average. */
inline constexpr double ABORT_RATE_STEP{0.1};

/** The backoff after an aborted attempt: the paper's leader oracle, approximated by spreading the retries apart. */
struct Backoff {
  std::chrono::microseconds base{DEFAULT_BACKOFF_BASE};  ///< the window of the first retry
  std::chrono::microseconds cap{DEFAULT_BACKOFF_CAP};    ///< the widest window

  // The backoff variants, in the order we added them. ADP_BACKOFF sets them at run time (Change 2, in
  // examples/adp_ycsb.cpp). With `reset_after`, `shrink` and `reset_abort_rate` at 0, the backoff is the original one.
  //
  // - The original fixed window: every operation starts at `base` and doubles its window on each abort, up to `cap`.
  // - Change 3, `reset_after`: after this many aborts in one operation, its window drops back to `base`. Purpose:
  //   stop an unlucky operation from waiting longer and longer.
  // - Change 4, `shrink`: any value above 0 makes the register keep its window between operations. The window
  //   doubles on each abort and loses 1/shrink of its size after an operation without one, so 1 resets it to
  //   `base`. Purpose: a busy key keeps a wide window, and a quiet key returns to `base`.
  // - Change 6, `reset_abort_rate`: only with `shrink` above 0. Above this running average of aborts per operation, an
  //   operation without an abort resets the window to `base` instead of shrinking it. Purpose: stop a client that
  //   aborts often from drifting up to `cap`.

  // Change 3 of 7: the window resets after this many aborts. Used in back_off().
  /// The number of aborts after which the window drops back to base; at 0, the window never drops it
  std::uint64_t reset_after{0};

  // Change 4 of 7: the adaptive backoff window. Used in back_off() and finish().
  // The adaptive window: an operation without an abort takes 1/shrink off the window; 0 turns it off.
  std::uint64_t shrink{0};

  // Change 6 of 7: the reset switch of the adaptive window. Used in finish().
  // The abort rate above which an operation without an abort resets the window to base; 0 turns it off.
  double reset_abort_rate{0};
};

/** What a handle counted, over its life. */
struct Statistics {
  std::uint64_t operations{0};  ///< operations completed
  std::uint64_t reads{0};       ///< of which reads
  std::uint64_t fast_reads{0};  ///< of which reads that ended on their survey
  std::uint64_t attempts{0};    ///< ranked attempts started: operations not ended by a survey, aborts and refreshes
  std::uint64_t aborts{0};      ///< attempts aborted, each followed by a backoff
  std::uint64_t refreshes{0};   ///< attempts restarted at once: refreshes and catch-ups (\see Operation)
  std::uint64_t rounds{0};      ///< compare-and-swap rounds issued
};

/**
 * A linearizable read/write register by Active Disk Paxos over the message plane of commpass. One operation at a time
 * per handle: the blocking `read` and `write`, or the asynchronous `read_async` and `write_async`, whose callback runs
 * on the loop thread. Several handles (several registers) keep several operations in flight. The handle neither copies
 * nor moves, because its callbacks hold its address.
 */
template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "a read constructs its value");
  static_assert(sizeof(Slot<T>) <= commpass::registers::MAX_VALUE_SIZE / 2,
                "a compare-and-swap carries two slots in one packet: the value caps at 488 bytes");

 public:
  /** The completion of an asynchronous operation: the value a read returned, or the written value for a write. */
  using Done = std::function<void(const T &)>;

  /**
   * Create the register `name` on the message plane, on every node in the same way, between `init` and `run`. With
   * `fast_read`, a read first tries the survey (\see Operation).
   * \throws `ConfigError` (`register-config`) when the name is taken or the cluster has no replica.
   */
  AtomicRegister(commpass::Commpass &instance, const std::string &name, bool fast_read = false, Backoff backoff = {})
      : m_instance(instance),
        m_register(instance.create_register<Slot<T>>(name, {.plane = commpass::registers::Plane::MESSAGE})),
        m_fast_read(fast_read), m_backoff(backoff), m_known(m_register.replicas()),
        m_random(std::hash<std::string>{}(name) + m_register.wid()) {}

  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister(AtomicRegister &&) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;

  /** Stops the backoff timer, whose body holds this handle's address. */
  ~AtomicRegister() {
    if (m_timer.valid()) {
      m_timer.stop();
    }
  }

  /**
   * Read linearizably, stepping the loop until the value is in. From the loop thread, outside its callbacks. Throws
   * `std::logic_error` when an operation of this handle is in flight. Throws `std::runtime_error` when a round failed:
   * a replica is unreachable or holds another register.
   */
  [[nodiscard]] T read() {
    std::optional<T> result;
    start(false, T{}, [&result](const T &value) { result = value; });
    while (!result.has_value()) {
      (void) m_instance.step();
    }
    return *result;
  }

  /**
   * Write linearizably, stepping the loop until the write committed. The rules and the throws are those of `read`.
   */
  void write(const T &value) {
    bool done = false;
    start(true, value, [&done](const T &) { done = true; });
    while (!done) {
      (void) m_instance.step();
    }
  }

  /**
   * Start a read and return at once. `on_done` runs on the loop thread with the value. It may run before this returns
   * (a single-node cluster serves inline), and it may start the next operation of this handle. On a single node such
   * a chain of operations nests one call deeper per operation, so a long chain is started from the loop instead, as
   * the benchmark does. Throws `std::logic_error` when an operation of this handle is in flight.
   */
  void read_async(Done on_done) { start(false, T{}, std::move(on_done)); }

  /**
   * Start a write and return at once; `on_done` runs on the loop thread once it committed. The rules and the throws
   * are those of `read_async`.
   */
  void write_async(const T &value, Done on_done) { start(true, value, std::move(on_done)); }

  /** Whether an operation of this handle is in flight. */
  [[nodiscard]] bool busy() const { return m_operation.has_value(); }

  /** What this handle counted. */
  [[nodiscard]] const Statistics &statistics() const { return m_statistics; }

  /** The replicas of the register: the MEMBER-role nodes. */
  [[nodiscard]] std::size_t replicas() const { return m_register.replicas(); }

 private:
  /** Start an operation: its first attempt and the first round. */
  void start(bool is_write, const T &value, Done on_done) {
    if (m_operation.has_value()) {
      throw std::logic_error("active disk paxos: one operation at a time per register handle");
    }
    m_on_done = std::move(on_done);
    m_operation.emplace(is_write, value, m_register.wid(), m_known, m_floors, m_fast_read);
    m_written = value;
    m_attempt_in_operation = 0;
    issue_round();
  }

  /** Queue the swaps of the round on a fresh batch and await what the majority still lacks. */
  void issue_round() {
    assert(m_operation.has_value() && "a round belongs to an operation");
    m_requests = m_operation->round();
    m_round.reset();  // the previous round completed: its handle ends here
    m_round.emplace(m_register.batch());
    for (const Request<T> &request : m_requests) {
      m_round->cas(request.replica, request.expected, request.desired);
    }
    ++m_statistics.rounds;
    m_round->await_async(m_operation->needed(), [this](bool completed) { on_round(completed); });
  }

  /**
   * A round completed: feed its answers to the operation, then commit, back off, or go on with the next round. A
   * failed round ends the operation before it throws, so the handle can run the next one.
   */
  void on_round(bool completed) {
    if (!completed) {
      m_operation.reset();
      m_round.reset();
      m_on_done = nullptr;
      throw std::runtime_error(
          "active disk paxos: a round failed (a replica is unreachable or holds another register)");
    }
    assert(m_operation.has_value() && m_round.has_value() && "a completed round belongs to an operation");
    for (const Request<T> &request : m_requests) {
      if (m_round->ok(request.replica)) {
        m_operation->answer(request.replica, m_round->value(request.replica));
      }
    }
    m_operation->end_round();

    switch (m_operation->phase()) {
      case Operation<T>::Phase::COMMITTED: finish(); return;
      case Operation<T>::Phase::ABORTED: back_off(); return;
      case Operation<T>::Phase::SURVEY:
      case Operation<T>::Phase::RANKED_READ:
      case Operation<T>::Phase::RANKED_WRITE: issue_round(); return;
    }
  }

  /**
   * After aborting, retry after a random delay in a window. The window doubles per abort, up to the cap. It
   * starts from base for each operation or, with the adaptive window (shrink > 0), from the window the register kept.
   */
  void back_off() {
    ++m_statistics.aborts;

    std::int64_t window = 0;

    // Change 4 of 7: the adaptive backoff window.
    // With shrink above 0, each register keeps its window between operations, and finish() shrinks it after an
    // operation without an abort. The purpose is that a busy key keeps a wide window, and a quiet key returns to base.
    if (m_backoff.shrink > 0) {
      // Wait within the kept window, then double it for the next abort, of this or a later operation.
      window = m_window;

      m_window = std::min<std::int64_t>(m_window * 2, m_backoff.cap.count());
    } else {
      // The fixed window: base, 2 base, 4 base, ... for each abort of this operation, until the cap stops it.
      window = m_backoff.base.count();

      for (std::uint64_t doubling = 0; doubling < m_attempt_in_operation && window < m_backoff.cap.count();
           ++doubling) {
        window *= 2;
      }

      window = std::min<std::int64_t>(window, m_backoff.cap.count());

      // Change 3 of 7: reset_after.
      // After X number of aborts in this operation, every further retry uses the first, smallest window.
      // The idea is to stop an unlucky operation from waiting longer and longer.
      if (m_backoff.reset_after > 0 && m_attempt_in_operation >= m_backoff.reset_after) {
        window = m_backoff.base.count();
      }
    }

    ++m_attempt_in_operation;
    const std::int64_t delay = std::uniform_int_distribution<std::int64_t>(0, window)(m_random);
    if (delay == 0) {
      retry();
      return;
    }

    const auto after = std::chrono::microseconds(delay);
    if (m_timer.valid()) {
      m_timer.arm(after);
    } else {
      m_timer = m_instance.timeout(after, commpass::async::Policy::AUTO, [this] { retry(); });
    }
  }

  /** The next attempt of the operation in flight, with a higher rank. */
  void retry() {
    assert(m_operation.has_value() && "a retry belongs to an operation");
    m_operation->begin_attempt();
    issue_round();
  }

  /** The operation committed: end it, then hand its value to the callback, which may start the next one. */
  void finish() {
    assert(m_operation.has_value() && "a commit belongs to an operation");

    const bool was_write = m_operation->is_write();
    const T result = was_write ? m_written : m_operation->target().value;

    m_statistics.attempts += m_operation->attempts();
    m_statistics.refreshes += m_operation->refreshes();

    if (m_operation->fast()) {
      ++m_statistics.fast_reads;
    }

    // Change 6 of 7: the reset switch of the adaptive window.
    // Each register keeps a running average of its aborts per operation: each operation moves it 10 % toward its own
    // count. Every operation updates it, aborted or not, so the average of a register that keeps losing rises.
    m_abort_rate = (ABORT_RATE_KEPT * m_abort_rate) + (ABORT_RATE_STEP * static_cast<double>(m_attempt_in_operation));

    // After an operation without an abort, the adaptive window comes down:
    // - Change 6 of 7, the reset branch: above reset_abort_rate, the window resets to base. This is to stop a
    //   register that aborts often from drifting up to the cap.
    // - Change 4 of 7, the else branch: otherwise the window loses 1/shrink of its size, down to base.
    if (m_backoff.shrink > 0 && m_attempt_in_operation == 0) {
      if (m_backoff.reset_abort_rate > 0 && m_abort_rate > m_backoff.reset_abort_rate) {
        m_window = m_backoff.base.count();
      } else {
        m_window = std::max<std::int64_t>(m_window - (m_window / static_cast<std::int64_t>(m_backoff.shrink)),
                                          m_backoff.base.count());
      }
    }

    m_operation.reset();
    m_round.reset();

    ++m_statistics.operations;

    if (!was_write) {
      ++m_statistics.reads;
    }

    const Done on_done = std::move(m_on_done);

    m_on_done = nullptr;

    on_done(result);
  }

  commpass::Commpass &m_instance;
  commpass::registers::Register<Slot<T>> m_register;
  bool m_fast_read;
  Backoff m_backoff;
  std::vector<Slot<T>> m_known;
  Floors m_floors;
  std::mt19937_64 m_random;
  commpass::async::TimerHandle m_timer;

  std::optional<Operation<T>> m_operation;
  std::optional<commpass::registers::Batch<Slot<T>>> m_round;
  std::vector<Request<T>> m_requests;
  Done m_on_done;
  T m_written{};
  std::uint64_t m_attempt_in_operation{0};

  // Change 4 of 7: the adaptive backoff window.
  std::int64_t m_window{m_backoff.base.count()};  ///< the adaptive window, kept from one operation to the next

  // Change 6 of 7: the reset switch of the adaptive window.
  double m_abort_rate{0};  ///< the running average of aborts per operation, compared with reset_abort_rate
  Statistics m_statistics;
};

}  // namespace active_disk_paxos
