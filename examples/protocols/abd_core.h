#pragma once

#include "abd_shared.h"
#include "commpass.h"
#include "runtime/registers/deadline.h"
#include "runtime/registers/tag.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

/*
 * The CAS-ABD core (the programs' layer): a multi-writer linearizable register built on the library's raw register
 * primitives, one two-phase driver over either plane. The query phase reads a quorum and takes the newest tag. The
 * install phase puts the target at a quorum with a seeded CAS loop; a read that found a full quorum already agreeing
 * skips it. The plane is one small interface (`MessagePlane`, `OneSidedPlane`: the register, its word, the packing).
 * The driver is the free functions after them, read top to bottom; `AtomicRegister` is the handle. Example code: a
 * pure consumer of the public API, used by `abd.cpp` and `abd_ycsb.cpp`, pinned by `tests/abd_test.cpp` and
 * `tests/abd_split_test.cpp`.
 */

namespace abd {

using commpass::registers::Deadline;
using commpass::registers::Tag;

using abd_shared::CasWord;
using abd_shared::ONE_SIDED_CLUSTER_CAP_TEXT;
using abd_shared::Stamped;

namespace detail {

using abd_shared::bit_of;
using abd_shared::cas_done;
using abd_shared::fast_read_ok;
using abd_shared::in_set;

/** Whether two words are the same bytes: what the primitive CAS compares (the words carry no padding). */
template<typename Word>
bool same_bytes(const Word &left, const Word &right) {
  return std::memcmp(&left, &right, sizeof(Word)) == 0;
}

}  // namespace detail

/** The plane a register is served on: the replicas' loops, or their NICs. */
enum class Plane : std::uint8_t { MESSAGE, ONE_SIDED };

/** A majority of `replicas`: what every phase waits for. */
constexpr std::size_t majority(std::size_t replicas) {
  return (replicas / 2) + 1;
}

/**
 * A set of replica ranks, one bit each. A rank is below 64, the width of the mask, and far above any cluster the
 * examples run.
 */
struct ReplicaSet {
  std::uint64_t bits{0};

  /** Whether `rank` is in the set. */
  [[nodiscard]] constexpr bool has(std::size_t rank) const { return detail::in_set(bits, rank); }

  /** Put `rank` in the set. */
  constexpr void add(std::size_t rank) { bits |= detail::bit_of(rank); }

  /** How many ranks are in the set. */
  [[nodiscard]] constexpr std::size_t count() const { return static_cast<std::size_t>(std::popcount(bits)); }
};

/**
 * What the query phase collected, carried into the install phase: each replica's word as last seen, and which
 * replicas have answered. A replica that never answered holds a default word. The install phase starts its CAS from
 * that word, and the first failed CAS returns the real one.
 */
template<typename Word>
struct Survey {
  std::vector<Word> words;
  ReplicaSet answered;

  /** A survey of `replicas` replicas, none answered yet. */
  explicit Survey(std::size_t replicas) : words(replicas) {}

  /** Record what `rank` holds. */
  void adopt(std::size_t rank, const Word &word) {
    words[rank] = word;
    answered.add(rank);
  }
};

/** The newest tag among a survey's answers: where it is, its bits, and how many answers agree with it. */
struct Newest {
  std::size_t rank{0};
  std::uint64_t tag_bits{0};
  std::size_t agreeing{0};
};

/**
 * What the driver asks of a plane. First the shape of the register: its replicas, this node's wid, a fresh batch. Then
 * the packing of a (seq, wid, value) triple into the plane's word and back.
 */
template<typename P>
concept RegisterPlane = requires(P &plane, const P &const_plane, const P::Word &word, std::uint64_t seq,
                                 std::uint16_t wid, const P::Value &value) {
  { const_plane.replicas() } -> std::convertible_to<std::size_t>;
  { const_plane.wid() } -> std::convertible_to<std::uint16_t>;
  { plane.batch() };
  { P::tag_bits(word) } -> std::same_as<std::uint64_t>;
  { P::seq_of(word) } -> std::same_as<std::uint64_t>;
  { P::make_target(seq, wid, value) } -> std::same_as<typename P::Word>;
  { P::value_of(word) } -> std::same_as<typename P::Value>;
};

/**
 * The message plane: the word is a `Stamped<T>` (the raw bits of the tag, then the value) in a register the replicas'
 * loops serve. It works on every backend and carries values up to the message plane's budget.
 */
template<typename T>
class MessagePlane {
 public:
  using Value = T;
  using Word = Stamped<T>;

  /**
   * Create the register `name` on the message plane, on this node.
   * \throws `ConfigError` (`register-config`) when the name is already taken on this instance.
   */
  MessagePlane(commpass::Commpass &instance, const std::string &name)
      : m_register(instance.create_register<Word>(name, {.plane = commpass::registers::Plane::MESSAGE})) {}

  /** How many replicas host the register. */
  [[nodiscard]] std::size_t replicas() const { return m_register.replicas(); }

  /** This node's writer id: the identity every node has, a CLIENT-role one included. */
  [[nodiscard]] std::uint16_t wid() const { return m_register.wid(); }

  /** A fresh batch of operations over the register. */
  [[nodiscard]] auto batch() { return m_register.batch(); }

  /** The tag's bits: the register's total order. */
  static std::uint64_t tag_bits(const Word &word) { return word.tag; }

  /** The proposal sequence of the word's tag. */
  static std::uint64_t seq_of(const Word &word) { return Tag{word.tag}.seq(); }

  /** The word a writer installs: the tag of (seq, wid) over `value`. */
  static Word make_target(std::uint64_t seq, std::uint16_t wid, const T &value) {
    return Word{Tag::make(seq, wid).raw, value};
  }

  /** The value a word carries. */
  static T value_of(const Word &word) { return word.value; }

 private:
  commpass::registers::Register<Word> m_register;
};

/**
 * The one-sided plane: the word is the replica's single 8-byte atomic word, packed as a `CasWord`. The replica's NIC
 * serves it with no CPU involved. It needs RDMA with atomics everywhere, values of at most 2 bytes and clusters of at
 * most 32.
 */
template<typename T>
class OneSidedPlane {
 public:
  using Value = T;
  using Word = std::uint64_t;

  /**
   * Create the register `name` on the one-sided plane, on this node. The two shape gates run first: they hold on every
   * host and give the useful error on a machine with no RDMA at all.
   * Throws `std::runtime_error` when T does not fit the 16 value bits of `CasWord`, or the cluster its 5-bit wid.
   * \throws `ConfigError` (`plane-unsupported`) when the backend has no one-sided plane or the device no atomics.
   * \throws `ConfigError` (`register-config`) when no word is left on a replica, or the name is already taken.
   */
  OneSidedPlane(commpass::Commpass &instance, const std::string &name) : m_register(create_checked(instance, name)) {}

  /** How many replicas host the register. */
  [[nodiscard]] std::size_t replicas() const { return m_register.replicas(); }

  /** This node's writer id: the identity every node has, a CLIENT-role one included. */
  [[nodiscard]] std::uint16_t wid() const { return m_register.wid(); }

  /** A fresh batch of operations over the register. */
  [[nodiscard]] auto batch() { return m_register.batch(); }

  /** The (seq, wid) bits of the word: the register's total order. */
  static std::uint64_t tag_bits(Word word) { return CasWord{word}.tag_bits(); }

  /** The proposal sequence of the word. */
  static std::uint64_t seq_of(Word word) { return CasWord{word}.seq(); }

  /**
   * The word a writer installs: (seq, wid, value) packed. The `if constexpr` keeps the body compilable for a T the
   * gate rejects at run time.
   */
  static Word make_target(std::uint64_t seq, std::uint16_t wid, const T &value) {
    if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
      std::uint16_t bits = 0;
      std::memcpy(&bits, &value, sizeof(T));
      return CasWord::make(seq, static_cast<std::uint8_t>(wid), bits).raw;
    } else {
      throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
    }
  }

  /** The value a word carries: its low 16 bits as a T. */
  static T value_of(Word word) {
    if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
      T out{};
      const std::uint16_t bits = CasWord{word}.value();
      std::memcpy(&out, &bits, sizeof(T));
      return out;
    } else {
      throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
    }
  }

 private:
  static commpass::registers::Register<Word> create_checked(commpass::Commpass &instance, const std::string &name) {
    if (sizeof(T) > CasWord::MAX_VALUE_BYTES) {
      throw std::runtime_error("ABD one-sided: value does not fit the CAS word (max 2 bytes)");
    }

    // `cluster_size()`, not the replica count: wids span every node of the cluster (clients mint tags too), so the
    // 5-bit wid bounds all of them.
    if (instance.cluster_size() > CasWord::MAX_MEMBERS) {
      throw std::runtime_error(ONE_SIDED_CLUSTER_CAP_TEXT);
    }

    return instance.create_register<Word>(name, {.plane = commpass::registers::Plane::ONE_SIDED});
  }

  commpass::registers::Register<Word> m_register;
};

// --- the driver ---
// The query phase, the install phase, then the two operations over them.

/**
 * The query phase: read every replica, wait for a majority, keep every answer that arrived.
 * \return the survey, or nothing when `deadline` expired first
 */
template<RegisterPlane P>
std::optional<Survey<typename P::Word>> query(P &plane, const Deadline &deadline) {
  const std::size_t replicas = plane.replicas();
  auto round = plane.batch();
  for (std::size_t rank = 0; rank < replicas; ++rank) {
    round.read(rank);
  }
  if (!deadline.await(round, majority(replicas))) {
    return std::nullopt;
  }

  Survey<typename P::Word> survey(replicas);
  for (std::size_t rank = 0; rank < replicas; ++rank) {
    if (round.ok(rank)) {
      survey.adopt(rank, round.value(rank));
    }
  }
  return survey;
}

/** The newest tag among the survey's answers, and how many of them agree with it. */
template<RegisterPlane P>
Newest newest_of(const Survey<typename P::Word> &survey) {
  Newest newest;
  for (std::size_t rank = 0; rank < survey.words.size(); ++rank) {
    if (!survey.answered.has(rank)) {
      continue;
    }
    const std::uint64_t bits = P::tag_bits(survey.words[rank]);
    if (newest.agreeing == 0 || bits > newest.tag_bits) {
      newest = Newest{.rank = rank, .tag_bits = bits, .agreeing = 1};
    } else if (bits == newest.tag_bits) {
      ++newest.agreeing;
    }
  }
  return newest;
}

/** The replicas whose seed already carries a tag at or past `target_bits`: they need no CAS. */
template<RegisterPlane P>
ReplicaSet already_at_or_past(const Survey<typename P::Word> &survey, std::uint64_t target_bits) {
  ReplicaSet done;
  for (std::size_t rank = 0; rank < survey.words.size(); ++rank) {
    if (survey.answered.has(rank) && P::tag_bits(survey.words[rank]) >= target_bits) {
      done.add(rank);
    }
  }
  return done;
}

/**
 * Harvest the answers of one CAS round. A replica whose CAS swapped, or whose word already carries a tag at or past
 * the target, is done (the obsolescence exit). One that lost to an older tag re-seeds with what it holds, for the next
 * round.
 */
template<RegisterPlane P, typename Round>
void harvest(const Round &round, std::uint64_t target_bits, Survey<typename P::Word> &survey, ReplicaSet &done) {
  for (std::size_t rank = 0; rank < survey.words.size(); ++rank) {
    if (done.has(rank) || !round.ok(rank)) {
      continue;
    }

    const typename P::Word observed = round.value(rank);  // the bytes before any swap
    const bool swapped = detail::same_bytes(observed, survey.words[rank]);
    if (detail::cas_done(swapped, P::tag_bits(observed), target_bits)) {
      done.add(rank);
    } else {
      survey.adopt(rank, observed);  // lost to an older tag: adopt what we saw, retry
    }
  }
}

/**
 * The install phase: install `target` at a majority with per-replica CAS rounds seeded with the query phase's words.
 * Each round CASes every replica not yet done and waits only for as many answers as the majority still needs. It
 * never waits for all: a crashed replica must not block the round. Then it harvests every answer that did arrive.
 * \return false when `deadline` expired first
 */
template<RegisterPlane P>
bool install(P &plane, const typename P::Word &target, Survey<typename P::Word> &survey, const Deadline &deadline) {
  const std::size_t replicas = plane.replicas();
  const std::size_t quorum = majority(replicas);
  const std::uint64_t target_bits = P::tag_bits(target);
  ReplicaSet done = already_at_or_past<P>(survey, target_bits);

  while (done.count() < quorum) {
    if (deadline.expired()) {
      return false;
    }

    auto round = plane.batch();
    for (std::size_t rank = 0; rank < replicas; ++rank) {
      if (!done.has(rank)) {
        round.cas(rank, survey.words[rank], target);
      }
    }
    if (!deadline.await(round, quorum - done.count())) {
      return false;
    }
    harvest<P>(round, target_bits, survey, done);
  }
  return true;
}

/**
 * Read linearizably: run the query phase and take the newest tag. A full majority agreeing on it is a fast read: the
 * value is already durable at a quorum, so the read costs one round trip. Otherwise the install phase writes the
 * newest pair back, which prevents a new-old inversion between two readers.
 * \param fast_reads the handle's count of fast reads, advanced on one
 * \return the value, or nothing when `deadline` expired first
 */
template<RegisterPlane P>
std::optional<typename P::Value> read_with(P &plane, const Deadline &deadline, std::uint64_t &fast_reads) {
  std::optional<Survey<typename P::Word>> survey = query(plane, deadline);
  if (!survey) {
    return std::nullopt;
  }

  const Newest newest = newest_of<P>(*survey);
  const typename P::Word newest_word = survey->words[newest.rank];
  if (detail::fast_read_ok(newest.agreeing, majority(plane.replicas()))) {
    ++fast_reads;
    return P::value_of(newest_word);
  }

  if (!install(plane, newest_word, *survey, deadline)) {
    return std::nullopt;
  }
  return P::value_of(newest_word);
}

/**
 * Write linearizably: run the query phase for the newest tag, then the install phase with the target (seq, wid,
 * `value`). The wid is this node's. The seq is one past the larger of the newest tag's seq and `last_seq`, the last
 * proposal of this handle.
 *
 * A writer must never propose the same seq twice, not even across an attempt it gave up on. A write that timed out
 * may have left (seq, wid) at a replica the next query quorum misses. Reusing that seq for a different value would
 * make one tag name two values. The obsolescence exit would then retire the replica still holding the old bytes. Two
 * successive reads could then return the old value then the new one with no write in between. The query's max is
 * therefore only a floor; the handle's own last proposal is the other. Reads are unaffected: their write-back
 * reissues the tag they found with the value they found. The floor is per handle and in memory: a process restart
 * resets it, like every other piece of state here. The library persists nothing.
 * \param last_seq the handle's floor, advanced to the proposal
 * \return false when `deadline` expired first
 */
template<RegisterPlane P>
bool write_with(P &plane, const typename P::Value &value, const Deadline &deadline, std::uint64_t &last_seq) {
  std::optional<Survey<typename P::Word>> survey = query(plane, deadline);
  if (!survey) {
    return false;
  }

  const Newest newest = newest_of<P>(*survey);
  const std::uint64_t newest_seq = newest.agreeing == 0 ? 0 : P::seq_of(survey->words[newest.rank]);
  const std::uint64_t seq = std::max(newest_seq, last_seq) + 1;
  last_seq = seq;

  // `wid()`, not `self()`: the tag needs an identity every node has, and a CLIENT-role writer owns no replica rank
  // at all.
  const typename P::Word target = P::make_target(seq, plane.wid(), value);
  return install(plane, target, *survey, deadline);
}

// --- the handle ---

/**
 * A linearizable multi-writer register over either plane: the driver above, a plane chosen at construction, this
 * handle's fast-read count and proposal floor. It is move-only, because a copied handle would fork the floor. Two
 * handles sharing one wid could then reuse a proposal seq across an aborted write, and one tag would name two values.
 * That is the bug the floor exists to prevent. So a moved-from handle is hollow, and every operation on it throws
 * `std::runtime_error`.
 */
template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "ABD register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "read() constructs the out value");

 public:
  /**
   * Create the register `name` on `plane`, on this node (every node creates the same registers between init and run).
   * Throws `std::runtime_error` when the plane is one-sided and T is over 2 bytes or the cluster over 32 members.
   * \throws `ConfigError` (`register-config`) when the name is already taken on this instance.
   * \throws `ConfigError` (`plane-unsupported`) when this instance lacks the plane.
   */
  AtomicRegister(commpass::Commpass &instance, const std::string &name, Plane plane)
      : m_plane(open(instance, name, plane)) {}

  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;

  /**
   * Moves the handle: the plane, the count and the floor are copied across (the planes are copyable handles), and the
   * source is marked hollow. A defaulted move would leave the source fully operational over the same register and the
   * same wid, with its own copy of the floor. That is the forked-floor bug, reached through a use-after-move.
   */
  AtomicRegister(AtomicRegister &&other) noexcept
      : m_fast_reads(other.m_fast_reads), m_last_seq(other.m_last_seq), m_plane(other.m_plane) {
    other.m_engaged = false;
  }

  /**
   * Create the register `name` on the plane the instance can serve. That is the one-sided plane when the library's
   * `Plane::AUTO` rule for a word holds: the backend has the plane with atomics and a word is left
   * (`one_sided_supported`, `one_sided_words_left`). The example adds its own two gates: the value fits the 16 value
   * bits of the word and the cluster its 5-bit wid. Otherwise it is the message plane. The example decides before
   * creating rather than creating with `AUTO` because its two planes carry different value types (`Stamped<T>` on the
   * message plane, the packed word on the one-sided plane).
   */
  static AtomicRegister with_auto(commpass::Commpass &instance, const std::string &name) {
    const bool one_sided = sizeof(T) <= CasWord::MAX_VALUE_BYTES && instance.cluster_size() <= CasWord::MAX_MEMBERS
        && instance.one_sided_supported() && instance.one_sided_words_left() > 0;
    return AtomicRegister(instance, name, one_sided ? Plane::ONE_SIDED : Plane::MESSAGE);
  }

  /** The plane this register is served on. Throws `std::runtime_error` when this handle was moved from. */
  [[nodiscard]] Plane plane() const {
    require_engaged();
    return std::holds_alternative<OneSidedPlane<T>>(m_plane) ? Plane::ONE_SIDED : Plane::MESSAGE;
  }

  /**
   * Reads that completed in one round trip (no write-back), per node.
   * Throws `std::runtime_error` when this handle was moved from.
   */
  [[nodiscard]] std::uint64_t fast_reads() const {
    require_engaged();
    return m_fast_reads;
  }

  /** Read linearizably, with no deadline. Throws `std::runtime_error` when this handle was moved from. */
  [[nodiscard]] T read() {
    require_engaged();
    const std::optional<T> value = read_impl(std::nullopt);
    assert(value.has_value() && "a read without a deadline ends only with a value");
    return *value;
  }

  /**
   * Read linearizably, within `timeout`. Throws `std::runtime_error` when this handle was moved from.
   * \return the value, or nothing when `timeout` expired first
   */
  [[nodiscard]] std::optional<T> read(std::chrono::milliseconds timeout) {
    require_engaged();
    return read_impl(timeout);
  }

  /** Write linearizably, with no deadline. Throws `std::runtime_error` when this handle was moved from. */
  void write(const T &value) {
    require_engaged();
    (void) write_impl(value, std::nullopt);
  }

  /**
   * Write linearizably, within `timeout`. Throws `std::runtime_error` when this handle was moved from.
   * \return false when `timeout` expired first
   */
  bool write(const T &value, std::chrono::milliseconds timeout) {
    require_engaged();
    return write_impl(value, timeout);
  }

 private:
  using Planes = std::variant<MessagePlane<T>, OneSidedPlane<T>>;
  static_assert(std::is_nothrow_copy_constructible_v<Planes>,
                "the move copies the plane: the register handles are plain values");

  static Planes open(commpass::Commpass &instance, const std::string &name, Plane plane) {
    if (plane == Plane::ONE_SIDED) {
      return Planes{OneSidedPlane<T>(instance, name)};
    }
    return Planes{MessagePlane<T>(instance, name)};
  }

  /**
   * Refuse a moved-from handle, as the first act of every public operation. The source of a move keeps a working copy
   * of the plane, so only this check stops it. Even `plane()` and `fast_reads()` throw: an answer from either would
   * make a hollow handle look alive.
   */
  void require_engaged() const {
    if (!m_engaged) {
      throw std::runtime_error("ABD register handle was moved from");
    }
  }

  std::optional<T> read_impl(std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    return std::visit([&](auto &plane) { return read_with(plane, deadline, m_fast_reads); }, m_plane);
  }

  bool write_impl(const T &value, std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    return std::visit([&](auto &plane) { return write_with(plane, value, deadline, m_last_seq); }, m_plane);
  }

  std::uint64_t m_fast_reads{0};

  /** Monotone floor on this handle's proposals. \see write_with */
  std::uint64_t m_last_seq{0};
  Planes m_plane;
  bool m_engaged{true};
};

}  // namespace abd
