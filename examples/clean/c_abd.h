#pragma once
// ABD-C, the protocol: a multi-writer ABD atomic (linearizable) register built
// on commpass's raw register primitives (registers::Register / registers::Batch
// and the registers::Deadline budget helper), one driver for both planes.
// Every operation starts with the query: read a quorum, take the max tag.
// The install follows: a seeded CAS loop that installs the target at a quorum.
// A read that finds a full quorum already agreeing skips the install.
// Example code, not library code: a pure consumer of the public API.
// The paper's program (analysis/loc/programs/abd, frozen at the tag paper-2026-09) on the current API.
// examples/abd.cpp and the cores under examples/protocols/ are the measured originals.

#include "commpass.h"
#include "runtime/registers/deadline.h"
#include "runtime/registers/tag.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace cabd {

using commpass::registers::Deadline;
using commpass::registers::Plane;
using commpass::registers::Tag;

/** The message of the error the constructor throws for a one-sided cluster of more than 32 members: the wid of the
 * word below has 5 bits. */
inline constexpr const char *ONE_SIDED_CLUSTER_CAP_TEXT = "ABD one-sided: clusters cap at 32 members (5-bit wid)";

/**
 * One-sided packing: [seq:43 | wid:5 | value:16] in one 8-byte CAS word. The layout is ABD's choice for the raw word
 * the library hands out, which is why it lives here. It caps one-sided values at 2 bytes and one-sided clusters at
 * 32 writers. Other algorithms may pack differently. The 43-bit seq still budgets ~8.8 x 10^12 proposals per writer.
 */
struct CasWord {
  static constexpr unsigned SEQ_BITS = 43;
  static constexpr unsigned WID_BITS = 5;
  static constexpr unsigned VALUE_BITS = 16;
  static constexpr std::size_t MAX_VALUE_BYTES = VALUE_BITS / 8;

  /** The size of the wid space: every node of the cluster, whatever its role. Clients mint tags under their own wid
   * too. */
  static constexpr std::size_t MAX_MEMBERS = std::size_t{1} << WID_BITS;  // 2 to the power WID_BITS
  static_assert(SEQ_BITS + WID_BITS + VALUE_BITS == 64, "CasWord layout must fill the 8-byte CAS word");
  std::uint64_t raw{0};

  /** The word of (seq, wid, value). The wid is masked as defence in depth: the constructor's cluster gate is the
   * bound. */
  [[nodiscard]] static constexpr CasWord make(std::uint64_t seq, std::uint8_t wid, std::uint16_t value) {
    return CasWord{(seq << (WID_BITS + VALUE_BITS)) | ((std::uint64_t{wid} & (MAX_MEMBERS - 1)) << VALUE_BITS) | value};
  }

  /** The proposal's sequence number (the top 43 bits). */
  [[nodiscard]] constexpr std::uint64_t seq() const { return raw >> (WID_BITS + VALUE_BITS); }

  /** The writer's id (the 5 bits below the sequence). */
  [[nodiscard]] constexpr std::uint8_t wid() const {
    return static_cast<std::uint8_t>((raw >> VALUE_BITS) & (MAX_MEMBERS - 1));
  }

  /** The value (the low 16 bits). */
  [[nodiscard]] constexpr std::uint16_t value() const {
    return static_cast<std::uint16_t>(raw & ((std::uint64_t{1} << VALUE_BITS) - 1));
  }

  /** The (seq, wid) pair as one integer: the register's total order. */
  [[nodiscard]] constexpr std::uint64_t tag_bits() const { return raw >> VALUE_BITS; }

  constexpr auto operator<=>(const CasWord &) const = default;
};

/** Message-plane wire value: (tag, value) packed without padding, because the primitive CAS compares all bytes. */
template<typename T>
struct __attribute__((packed)) Stamped {
  std::uint64_t tag{0};  // Tag::raw
  T value{};
};

namespace detail {

// The full cores take the word's packing above and the helpers below from `examples/protocols/abd_shared.h` and
// `abd_core.h`. This program is one file by design, so it keeps its own copies.
// `examples/clean/tests/clean_abd_test.cpp` checks that every copy gives the same answers as the cores' one.

/**
 * The CAS loop's exit rule for one replica (the "obsolescence exit"). A replica is done when our CAS swapped, or when
 * the word it reports already carries a tag at least as new as the target's. In both cases the replica now stores >=
 * target, which is all the quorum certificate needs. The rule also catches our own earlier CAS whose reply was lost.
 */
constexpr bool cas_done(bool swapped, std::uint64_t observed_tag_bits, std::uint64_t target_tag_bits) {
  return swapped || observed_tag_bits >= target_tag_bits;
}

/** Fast read iff a full quorum of the collected answers agrees on the max. */
constexpr bool fast_read_ok(std::size_t agree_on_max, std::size_t quorum) {
  return agree_on_max >= quorum;
}

/** A majority of `replicas`: the quorum every phase waits for. */
constexpr std::size_t majority(std::size_t replicas) {
  return (replicas / 2) + 1;
}

/** Whether `rank` is in the set of replica ranks `mask` holds, one bit each: bit `rank` is set. A rank is below 64. */
constexpr bool in_set(std::uint64_t mask, std::size_t rank) {
  return ((mask >> rank) & 1U) != 0;
}

/** Puts `rank` in the set of replica ranks `mask` holds: sets bit `rank`. */
constexpr void add_to_set(std::uint64_t &mask, std::size_t rank) {
  mask |= std::uint64_t{1} << rank;
}

}  // namespace detail

/** The register. `T` travels as raw bytes. The plane is the message plane (any `T`) or the one-sided word (`T` of two
 * bytes at most). */
template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "ABD register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "read() constructs the out value");

 public:
  /**
   * Creates the register `name` on `instance`, on the message plane or the one-sided word. Throws `std::runtime_error`
   * when the plane is `Plane::AUTO` (`with_auto` resolves it), when a one-sided value is above two bytes, or when a
   * one-sided cluster is above 32 members. `create_register` throws the library's own errors.
   */
  AtomicRegister(commpass::Commpass &instance, const std::string &name, Plane plane) : m_plane(plane) {
    if (plane == Plane::AUTO) {
      throw std::runtime_error(
          "ABD: the plane is MESSAGE or ONE_SIDED here; with_auto() resolves AUTO against the cluster and the backend");
    }
    if (plane == Plane::ONE_SIDED) {
      if (sizeof(T) > CasWord::MAX_VALUE_BYTES) {
        throw std::runtime_error("ABD one-sided: value does not fit the CAS word (max 2 bytes)");
      }
      // cluster_size(), not the replica count: wids span every node of the cluster (clients mint tags too).
      if (instance.cluster_size() > CasWord::MAX_MEMBERS) {
        throw std::runtime_error(ONE_SIDED_CLUSTER_CAP_TEXT);
      }
      m_word.emplace(instance.create_register<std::uint64_t>(name, {.plane = Plane::ONE_SIDED}));
    } else {
      m_blob.emplace(instance.create_register<Stamped<T>>(name, {.plane = Plane::MESSAGE}));
    }
  }

  // Move-only: a copied handle would fork m_last_seq. Two handles sharing one wid could then reuse a proposal seq
  // across an aborted write: one (seq, wid) tag naming two values, the bug the monotone floor below prevents.
  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;

  /** Moves the register out of `other` and empties it: a defaulted move would leave the source a second writer under
   * the same wid. Every operation on an emptied handle throws `std::runtime_error`. */
  AtomicRegister(AtomicRegister &&other) noexcept
      : m_plane(other.m_plane), m_fast_reads(other.m_fast_reads), m_last_seq(other.m_last_seq), m_blob(other.m_blob),
        m_word(other.m_word) {
    other.m_blob.reset();
    other.m_word.reset();
  }

  ~AtomicRegister() = default;

  /** Creates the register on the plane the library would take. That is the one-sided plane when the value fits the
   * word, the cluster fits the wid and the backend serves one-sided words and has one left; the message plane
   * otherwise. */
  static AtomicRegister with_auto(commpass::Commpass &instance, const std::string &name) {
    const bool one_sided = sizeof(T) <= CasWord::MAX_VALUE_BYTES && instance.cluster_size() <= CasWord::MAX_MEMBERS
        && instance.one_sided_supported() && instance.one_sided_words_left() > 0;
    return AtomicRegister(instance, name, one_sided ? Plane::ONE_SIDED : Plane::MESSAGE);
  }

  /** The plane this register runs on. Throws `std::runtime_error` when this handle was moved from. */
  [[nodiscard]] Plane plane() const {
    require_engaged();
    return m_plane;
  }

  /** Reads that completed in one round trip (no write-back). Throws `std::runtime_error` when this handle was moved
   * from. */
  [[nodiscard]] std::uint64_t fast_reads() const {
    require_engaged();
    return m_fast_reads;
  }

  /** Reads the value, blocking until a quorum is reached. */
  [[nodiscard]] T read() {
    require_engaged();
    const std::optional<T> value = read_impl(std::nullopt);
    assert(value.has_value() && "a read without a deadline ends only with a value");
    return *value;
  }

  /** Reads the value within `timeout`; returns nothing when it expired first. */
  [[nodiscard]] std::optional<T> read(std::chrono::milliseconds timeout) {
    require_engaged();
    return read_impl(timeout);
  }

  /** Writes `value`, blocking until a quorum stores it. */
  void write(const T &value) {
    require_engaged();
    (void) write_impl(value, std::nullopt);
  }

  /** Writes `value` within `timeout`; returns false when it expired before a quorum stored the value. */
  bool write(const T &value, std::chrono::milliseconds timeout) {
    require_engaged();
    return write_impl(value, timeout);
  }

 private:
  void require_engaged() const {
    if (!m_blob && !m_word) {
      throw std::runtime_error("ABD register handle was moved from");
    }
  }

  Plane m_plane;
  std::uint64_t m_fast_reads{0};

  /** Monotone floor on this handle's proposals. \see write_with */
  std::uint64_t m_last_seq{0};
  std::optional<commpass::registers::Register<Stamped<T>>> m_blob;
  std::optional<commpass::registers::Register<std::uint64_t>> m_word;

  // --- the two packings behind one driver ---
  // A codec says how a plane's word packs the tag and the value. The driver reads a word through four functions: the
  // tag as one integer, the sequence number, the word of a new proposal, and the value.

  /** The message plane's packing: a `Stamped<T>`, the tag beside the value. */
  struct BlobCodec {
    using Word = Stamped<T>;

    static std::uint64_t tag_bits(const Word &word) { return word.tag; }

    static std::uint64_t seq(const Word &word) { return Tag{word.tag}.seq(); }

    static Word make_target(std::uint64_t seq, std::uint16_t wid, const T &value) {
      return Word{Tag::make(seq, wid).raw, value};
    }

    static T value(const Word &word) { return word.value; }
  };

  /** The one-sided plane's packing: one `CasWord`, the value in its low 16 bits. */
  struct WordCodec {
    using Word = std::uint64_t;

    static std::uint64_t tag_bits(const Word &word) { return CasWord{word}.tag_bits(); }

    static std::uint64_t seq(const Word &word) { return CasWord{word}.seq(); }

    static Word make_target(std::uint64_t seq, std::uint16_t wid, const T &value) {
      if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
        std::uint16_t bits = 0;
        std::memcpy(&bits, &value, sizeof(T));
        return CasWord::make(seq, static_cast<std::uint8_t>(wid), bits).raw;
      } else {
        throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
      }
    }

    static T value(const Word &word) {
      if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
        T out{};
        const std::uint16_t bits = CasWord{word}.value();
        std::memcpy(&out, &bits, sizeof(T));
        return out;
      } else {
        throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
      }
    }
  };

  // --- the driver ---

  template<typename Word>
  static bool words_equal(const Word &left, const Word &right) {
    return std::memcmp(&left, &right, sizeof(Word)) == 0;  // no padding: Stamped is packed
  }

  std::optional<T> read_impl(std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    if (m_plane == Plane::MESSAGE) {
      assert(m_blob.has_value() && "the constructor creates the register of the plane it resolved");
      return read_with<BlobCodec>(*m_blob, deadline);
    }
    assert(m_word.has_value() && "the constructor creates the register of the plane it resolved");
    return read_with<WordCodec>(*m_word, deadline);
  }

  bool write_impl(const T &value, std::optional<std::chrono::milliseconds> timeout) {
    const Deadline deadline(timeout);
    if (m_plane == Plane::MESSAGE) {
      assert(m_blob.has_value() && "the constructor creates the register of the plane it resolved");
      return write_with<BlobCodec>(*m_blob, value, deadline);
    }
    assert(m_word.has_value() && "the constructor creates the register of the plane it resolved");
    return write_with<WordCodec>(*m_word, value, deadline);
  }

  /** Runs the query: reads every replica, waits for a quorum and collects what arrived into `seeds`. `have` is the set
   * of ranks whose word arrived. Returns false when the deadline expired first. */
  template<typename Codec, typename Reg>
  bool query_phase(Reg &reg, std::vector<typename Codec::Word> &seeds, std::uint64_t &have, const Deadline &deadline) {
    const std::size_t n = reg.replicas();
    auto batch = reg.batch();
    for (std::size_t rank = 0; rank < n; ++rank) {
      batch.read(rank);
    }
    if (!deadline.await(batch, detail::majority(n))) {
      return false;
    }

    for (std::size_t rank = 0; rank < n; ++rank) {
      if (batch.ok(rank)) {
        seeds[rank] = batch.value(rank);
        detail::add_to_set(have, rank);
      }
    }
    return true;
  }

  /**
   * Runs the install: puts `target` at a quorum with per-replica CAS rounds, seeded with the words the query collected.
   * Each round CASes every not-yet-done replica and waits only for as many answers as the quorum still needs.
   * It never waits for all: a crashed replica must not block the round. It then harvests every answer that did arrive.
   * `have` is the set of seeded ranks, and `done` the set of ranks that store the target or newer. Returns false when
   * the deadline expired first.
   */
  template<typename Codec, typename Reg>
  // NOLINTNEXTLINE(readability-function-cognitive-complexity): the paper's install phase, kept in one piece
  bool install_phase(Reg &reg, const Codec::Word &target, std::vector<typename Codec::Word> &seeds, std::uint64_t have,
                     const Deadline &deadline) {
    const std::size_t n = reg.replicas();
    const std::size_t quorum = detail::majority(n);
    const std::uint64_t target_bits = Codec::tag_bits(target);
    std::uint64_t done = 0;
    std::size_t done_count = 0;

    for (std::size_t rank = 0; rank < n; ++rank) {  // a seed already at or past the target needs no CAS
      if (detail::in_set(have, rank) && Codec::tag_bits(seeds[rank]) >= target_bits) {
        detail::add_to_set(done, rank);
        ++done_count;
      }
    }

    // One CAS round per turn, until a quorum stores the target or newer.
    while (done_count < quorum) {
      if (deadline.expired()) {
        return false;
      }

      auto batch = reg.batch();
      for (std::size_t rank = 0; rank < n; ++rank) {
        if (!detail::in_set(done, rank)) {
          // An unseeded rank (its query read never arrived) starts from a default word; its first failed CAS teaches
          // us the real one.
          batch.cas(rank, detail::in_set(have, rank) ? seeds[rank] : typename Codec::Word{}, target);
        }
      }
      if (!deadline.await(batch, quorum - done_count)) {
        return false;
      }

      for (std::size_t rank = 0; rank < n; ++rank) {
        if (detail::in_set(done, rank) || !batch.ok(rank)) {
          continue;
        }
        const auto observed = batch.value(rank);  // the bytes before any swap
        const auto expected = detail::in_set(have, rank) ? seeds[rank] : typename Codec::Word{};
        if (detail::cas_done(words_equal(observed, expected), Codec::tag_bits(observed), target_bits)) {
          detail::add_to_set(done, rank);
          ++done_count;
        } else {
          seeds[rank] = observed;  // lost to an older tag: adopt what we saw, retry
          detail::add_to_set(have, rank);
        }
      }
    }

    return true;
  }

  /** Reads: runs the query, then returns the max word's value. A full quorum agreeing on the max is a fast read;
   * otherwise the max is installed first. Returns nothing when the deadline expires. */
  template<typename Codec, typename Reg>
  std::optional<T> read_with(Reg &reg, const Deadline &deadline) {
    const std::size_t n = reg.replicas();
    const std::size_t quorum = detail::majority(n);
    std::vector<typename Codec::Word> seeds(n);
    std::uint64_t have = 0;
    if (!query_phase<Codec>(reg, seeds, have, deadline)) {
      return std::nullopt;
    }

    // The max tag among the collected words, and how many of them carry it.
    std::size_t best = 0;
    std::uint64_t best_bits = 0;
    std::size_t agree = 0;
    for (std::size_t rank = 0; rank < n; ++rank) {
      if (!detail::in_set(have, rank)) {  // the query collected no word from that rank
        continue;
      }
      const std::uint64_t bits = Codec::tag_bits(seeds[rank]);
      if (agree == 0 || bits > best_bits) {
        best = rank;
        best_bits = bits;
        agree = 1;
      } else if (bits == best_bits) {
        ++agree;
      }
    }

    const auto max_word = seeds[best];
    if (detail::fast_read_ok(agree, quorum)) {
      ++m_fast_reads;  // the max is already durable at a quorum: 1 RTT
      return Codec::value(max_word);
    }
    // The write-back: the max goes to a quorum before the read returns, which prevents a new-old inversion.
    if (!install_phase<Codec>(reg, max_word, seeds, have, deadline)) {
      return std::nullopt;
    }
    return Codec::value(max_word);
  }

  /** Writes: runs the query, picks a tag above every tag seen and above this handle's last proposal, then runs the
   * install. Returns false when the deadline expires. */
  template<typename Codec, typename Reg>
  bool write_with(Reg &reg, const T &value, const Deadline &deadline) {
    const std::size_t n = reg.replicas();
    std::vector<typename Codec::Word> seeds(n);
    std::uint64_t have = 0;
    if (!query_phase<Codec>(reg, seeds, have, deadline)) {
      return false;
    }

    // The sequence number of the max tag among the collected words.
    std::uint64_t max_seq = 0;
    std::uint64_t best_bits = 0;
    bool any = false;
    for (std::size_t rank = 0; rank < n; ++rank) {
      if (!detail::in_set(have, rank)) {  // the query collected no word from that rank
        continue;
      }
      const std::uint64_t bits = Codec::tag_bits(seeds[rank]);
      if (!any || bits > best_bits) {
        best_bits = bits;
        max_seq = Codec::seq(seeds[rank]);
        any = true;
      }
    }

    // A writer must never propose the same seq twice, not even across an attempt it gave up on. A write that timed
    // out may have left (seq, wid) at a replica the next query quorum misses. Reusing that seq for a different
    // value would make one tag name two values. The query's max is therefore only a floor. The handle's own last
    // proposal is the other floor (per handle, in memory: a restart resets it, like every other piece of state here).
    const std::uint64_t seq = std::max(max_seq, m_last_seq) + 1;
    m_last_seq = seq;

    // wid(), not self(): the tag needs an identity every node has, and a writer in the client role owns no replica
    // rank.
    const auto target = Codec::make_target(seq, reg.wid(), value);
    return install_phase<Codec>(reg, target, seeds, have, deadline);
  }
};

}  // namespace cabd
