#pragma once

#include "abd_shared.h"
#include "commpass.h"
#include "runtime/registers/deadline.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

/*
 * The CAS-ABD register on the one-sided plane alone (the programs' layer): a single-plane, self-contained rendition of
 * `abd_core.h`. It is kept for the reader who wants one plane with no interface between the driver and the register.
 * The wire value is concretely the 8-byte `CasWord`, the register concretely `registers::Register<std::uint64_t>`.
 * `abd_core.h` is the canonical implementation; this file exists beside it, never instead of it. A protocol fix must
 * therefore land in both (the split test pins the rules). Used by `abd_onesided.cpp`; pinned by
 * `tests/abd_split_test.cpp`.
 */

namespace abd_onesided {

using commpass::registers::Deadline;

using abd_shared::CasWord;
using abd_shared::ONE_SIDED_CLUSTER_CAP_TEXT;

namespace detail {

using abd_shared::bit_of;
using abd_shared::cas_done;
using abd_shared::fast_read_ok;
using abd_shared::in_set;

}  // namespace detail

/**
 * A linearizable multi-writer register served straight from the replicas' NICs: read is a one-sided READ, the install
 * loop a one-sided CAS, and the replica's CPU is never involved. Every operation starts with the query phase: read a
 * quorum, take the max tag. The install phase follows: a seeded CAS loop puts the target at a quorum. A read that
 * finds a full quorum already agreeing skips the install phase.
 */
template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "ABD register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "read() constructs the out value");

  /** The word this driver CASes: the replica's single 8-byte atomic word. */
  using Word = std::uint64_t;

 public:
  /**
   * Create the register `name` on the one-sided plane, on this node.
   * Throws `std::runtime_error` when T does not fit the 16 value bits of `CasWord`, or the cluster its 5-bit wid.
   * \throws `ConfigError` (`plane-unsupported`) when the backend has no one-sided plane or the device no atomics.
   * \throws `ConfigError` (`register-config`) when no word is left on a replica, or the name is already taken.
   */
  AtomicRegister(commpass::Commpass &instance, const std::string &name) {
    // The two shape gates run before `create_register`. They are properties of this packing and hold on every host.
    // They also give the useful error on a machine with no RDMA at all.
    if (sizeof(T) > CasWord::MAX_VALUE_BYTES) {
      throw std::runtime_error("ABD one-sided: value does not fit the CAS word (max 2 bytes)");
    }

    // `cluster_size()`, not the replica count: wids span every node of the cluster (clients mint tags too), so the
    // 5-bit wid bounds all of them.
    if (instance.cluster_size() > CasWord::MAX_MEMBERS) {
      throw std::runtime_error(ONE_SIDED_CLUSTER_CAP_TEXT);
    }

    m_register.emplace(instance.create_register<Word>(name, {.plane = commpass::registers::Plane::ONE_SIDED}));
  }

  // Move-only. A copied handle would fork `m_last_seq`. Two handles sharing one wid could then reuse a proposal seq
  // across an aborted write, letting one (seq, wid) tag name two different values. That is the exact bug the monotone
  // floor below exists to prevent. \see write_impl
  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;

  /**
   * Moves the handle and empties the source. A defaulted move would fork the floor like a copy. Moving a
   * `std::optional` leaves the source engaged (only its value is moved from), and `m_last_seq` is a scalar that gets
   * copied. The moved-from handle would stay fully operational, with its own floor, over the same register and the
   * same wid. Two writers with one wid and two floors reuse a (seq, wid) tag for two values. That is the
   * linearizability bug the floor exists to prevent, reached through a use-after-move instead of a copy. So the source
   * is emptied here, and every public operation throws on an emptied handle.
   */
  AtomicRegister(AtomicRegister &&other) noexcept
      : m_fast_reads(other.m_fast_reads), m_last_seq(other.m_last_seq), m_register(other.m_register) {
    // A plain copy, not a move: the handle is trivially copyable, and the reset below is what empties the source.
    other.m_register.reset();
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
  /**
   * Refuse a moved-from handle, as the first act of every public operation. The move emptied it, so it owns no
   * register. Even `fast_reads()` throws: an answer would make a hollow handle look alive.
   */
  void require_engaged() const {
    if (!m_register) {
      throw std::runtime_error("ABD register handle was moved from");
    }
  }

  /** The register. Every public operation checked that this handle still holds it (\see require_engaged). */
  [[nodiscard]] commpass::registers::Register<Word> &reg() {
    assert(m_register.has_value() && "the public operations call require_engaged first");
    return *m_register;
  }

  std::uint64_t m_fast_reads{0};

  /** Monotone floor on this handle's proposals. \see write_impl */
  std::uint64_t m_last_seq{0};
  std::optional<commpass::registers::Register<Word>> m_register;

  // --- the packing, spelled out ---

  /** The (seq, wid) bits of the word: the register's total order. */
  static std::uint64_t tag_bits(Word word) { return CasWord{word}.tag_bits(); }

  /** The proposal sequence of the word. */
  static std::uint64_t seq_of(Word word) { return CasWord{word}.seq(); }

  /** The word a writer installs: (seq, wid, value) packed. */
  static Word make_target(std::uint64_t seq, std::uint16_t wid, const T &value) {
    // The `if constexpr` keeps this compilable for a T the constructor rejects. The shape gate is a runtime throw, so
    // the body must still type check for, say, a 4-byte T that never reaches here.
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

  // --- the driver ---

  /**
   * The query phase: read every replica, wait for a quorum, collect what arrived.
   * \param seeds each replica's word as read, by rank
   * \param have the set of ranks that answered
   * \return false when `deadline` expired first
   */
  bool query_phase(std::vector<Word> &seeds, std::uint64_t &have, const Deadline &deadline) {
    const std::size_t replicas = reg().replicas();
    auto round = reg().batch();
    for (std::size_t rank = 0; rank < replicas; ++rank) {
      round.read(rank);
    }
    if (!deadline.await(round, (replicas / 2) + 1)) {
      return false;
    }

    for (std::size_t rank = 0; rank < replicas; ++rank) {
      if (round.ok(rank)) {
        seeds[rank] = round.value(rank);
        have |= detail::bit_of(rank);
      }
    }
    return true;
  }

  /**
   * Harvest the answers of one CAS round. A replica whose CAS swapped, or whose word already carries a tag at or past
   * the target, is done. One that lost to an older tag re-seeds with what it holds, for the next round.
   */
  template<typename Round>
  void harvest_round(const Round &round, std::uint64_t target_bits, std::vector<Word> &seeds, std::uint64_t &have,
                     std::uint64_t &done, std::size_t &done_count) {
    for (std::size_t rank = 0; rank < seeds.size(); ++rank) {
      if (detail::in_set(done, rank) || !round.ok(rank)) {
        continue;
      }

      const Word observed = round.value(rank);  // the bytes before any swap
      const Word expected = detail::in_set(have, rank) ? seeds[rank] : Word{};
      if (detail::cas_done(observed == expected, tag_bits(observed), target_bits)) {
        done |= detail::bit_of(rank);
        ++done_count;
      } else {
        seeds[rank] = observed;  // lost to an older tag: adopt what we saw, retry
        have |= detail::bit_of(rank);
      }
    }
  }

  /**
   * The install phase: install `target` at a quorum with per-replica CAS rounds, seeded with the query phase's words.
   * Each round CASes every replica not yet done and waits only for as many answers as the quorum still needs. It
   * never waits for all: a crashed replica must not block the round. Then it harvests every answer that did arrive.
   * \return false when `deadline` expired first
   */
  bool install_phase(Word target, std::vector<Word> &seeds, std::uint64_t have, const Deadline &deadline) {
    const std::size_t replicas = reg().replicas();
    const std::size_t quorum = (replicas / 2) + 1;
    const std::uint64_t target_bits = tag_bits(target);

    // A replica whose seed already carries a tag at or past the target needs no CAS.
    std::uint64_t done = 0;
    std::size_t done_count = 0;
    for (std::size_t rank = 0; rank < replicas; ++rank) {
      if (detail::in_set(have, rank) && tag_bits(seeds[rank]) >= target_bits) {
        done |= detail::bit_of(rank);
        ++done_count;
      }
    }

    while (done_count < quorum) {
      if (deadline.expired()) {
        return false;
      }

      auto round = reg().batch();
      for (std::size_t rank = 0; rank < replicas; ++rank) {
        if (!detail::in_set(done, rank)) {
          // An unseeded rank (its query-phase read never arrived) starts from a default word. Its first failed CAS
          // returns the real one.
          round.cas(rank, detail::in_set(have, rank) ? seeds[rank] : Word{}, target);
        }
      }
      if (!deadline.await(round, quorum - done_count)) {
        return false;
      }
      harvest_round(round, target_bits, seeds, have, done, done_count);
    }
    return true;
  }

  /**
   * Read linearizably: run the query phase and take the newest tag among the answers. A full quorum agreeing on it is
   * a fast read. Otherwise the install phase writes the newest pair back.
   * \return the value, or nothing when `timeout` expired first
   */
  std::optional<T> read_impl(std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    const std::size_t replicas = reg().replicas();
    const std::size_t quorum = (replicas / 2) + 1;
    std::vector<Word> seeds(replicas);
    std::uint64_t have = 0;
    if (!query_phase(seeds, have, deadline)) {
      return std::nullopt;
    }

    // The newest tag among the answers, and how many of them agree with it.
    std::size_t best = 0;
    std::uint64_t best_bits = 0;
    std::size_t agree = 0;
    for (std::size_t rank = 0; rank < replicas; ++rank) {
      if (!detail::in_set(have, rank)) {
        continue;
      }
      const std::uint64_t bits = tag_bits(seeds[rank]);
      if (agree == 0 || bits > best_bits) {
        best = rank;
        best_bits = bits;
        agree = 1;
      } else if (bits == best_bits) {
        ++agree;
      }
    }
    const Word max_word = seeds[best];

    // The fast read: the newest tag is already durable at a quorum, so the read took one round trip.
    if (detail::fast_read_ok(agree, quorum)) {
      ++m_fast_reads;
      return value_of(max_word);
    }

    // The write-back: the newest pair goes to a quorum first, which prevents a new-old inversion between two readers.
    if (!install_phase(max_word, seeds, have, deadline)) {
      return std::nullopt;
    }
    return value_of(max_word);
  }

  /**
   * Write linearizably: run the query phase for the newest tag, then the install phase with a newer one. The new tag
   * is one seq past the newest (and past this handle's own last proposal), under this node's wid.
   * \return false when `timeout` expired first
   */
  bool write_impl(const T &value, std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    const std::size_t replicas = reg().replicas();
    std::vector<Word> seeds(replicas);
    std::uint64_t have = 0;
    if (!query_phase(seeds, have, deadline)) {
      return false;
    }

    // The seq of the newest tag among the answers.
    std::uint64_t max_seq = 0;
    std::uint64_t best_bits = 0;
    bool any = false;
    for (std::size_t rank = 0; rank < replicas; ++rank) {
      if (!detail::in_set(have, rank)) {
        continue;
      }
      const std::uint64_t bits = tag_bits(seeds[rank]);
      if (!any || bits > best_bits) {
        best_bits = bits;
        max_seq = seq_of(seeds[rank]);
        any = true;
      }
    }

    // A writer must never propose the same seq twice, not even across an attempt it gave up on. A write that timed
    // out may have left (seq, wid) at a replica the next query quorum misses. Reusing that seq for a different value
    // would make one tag name two values. The obsolescence exit would then retire the replica still holding the old
    // bytes. Two successive reads could then return the old value then the new one with no write in between. The
    // query's max is therefore only a floor; the handle's own last proposal is the other. Reads are unaffected: their
    // write-back reissues the tag they found with the value they found.
    //
    // The floor is per handle and in memory: a process restart resets it, like every other piece of state here. The
    // library persists nothing.
    const std::uint64_t seq = std::max(max_seq, m_last_seq) + 1;
    m_last_seq = seq;

    // `wid()`, not `self()`: the tag needs an identity every node has, and a CLIENT-role writer owns no replica rank
    // at all.
    const Word target = make_target(seq, reg().wid(), value);
    return install_phase(target, seeds, have, deadline);
  }
};

}  // namespace abd_onesided
