#pragma once
// ABD-C, the protocol: a multi-writer ABD atomic (linearizable) register built
// on commpass's raw register primitives (dsm::Register / dsm::Batch and the
// dsm::Deadline budget helper), one driver for both planes. Every operation is
// phase 1 (read a quorum, take the max tag) then, unless a read finds a full
// quorum already agreeing, phase 2 (a seeded CAS loop installing the target
// at a quorum). Example code, not library code: a pure consumer of the public
// API. The copy the paper counts; examples/abd_core.h is the measured original.
#include "commpass.h"
#include "dsm/deadline.h"
#include "dsm/tag.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace abd {

using commpass::dsm::Deadline;
using commpass::dsm::Tag;

/**
 * The cluster gate's refusal, shared with the one-sided rendition and pinned
 * verbatim (in both copies) by AbdSplitRules.ClusterCapMessageIsTheSameInBothCores:
 * no unit rig can build the 33-member cluster that fires it.
 */
inline constexpr const char *ONE_SIDED_CLUSTER_CAP_MESSAGE = "ABD one-sided: clusters cap at 32 members (5-bit wid)";

/**
 * One-sided packing: [seq:43 | wid:5 | value:16] in one 8-byte CAS word.
 * This is ABD's layout CHOICE for the raw word the library hands out --
 * which is why it lives here and caps one-sided values at 2 bytes and
 * one-sided clusters at 32 writers. Other algorithms may pack differently.
 * The 43-bit seq still budgets ~8.8 x 10^12 proposals per writer.
 */
struct CasWord {
  static constexpr unsigned SEQ_BITS = 43;
  static constexpr unsigned WID_BITS = 5;
  static constexpr unsigned VALUE_BITS = 16;
  static constexpr std::size_t MAX_VALUE_BYTES = VALUE_BITS / 8;
  /**
   * The size of the WID SPACE: every node of the cluster, whatever its role --
   * clients mint tags under their own wid too, so the 5-bit field bounds all of
   * them, not just the nodes hosting a replica. (MEMBERS, not REPLICAS: the
   * gate that raises it reads `cluster_size()`, and its message says members.)
   */
  static constexpr std::size_t MAX_MEMBERS = std::size_t{1} << WID_BITS;
  static_assert(SEQ_BITS + WID_BITS + VALUE_BITS == 64, "CasWord layout must fill the 8-byte CAS word");

  std::uint64_t raw{0};

  [[nodiscard]] static constexpr CasWord make(std::uint64_t seq, std::uint8_t wid, std::uint16_t value) {
    // wid is masked as defense in depth -- the constructor's cluster gate is
    // the real bound; this only keeps a stray wid out of the seq field.
    return CasWord{(seq << (WID_BITS + VALUE_BITS)) | ((std::uint64_t{wid} & (MAX_MEMBERS - 1)) << VALUE_BITS)
                   | value};
  }
  [[nodiscard]] constexpr std::uint64_t seq() const { return raw >> (WID_BITS + VALUE_BITS); }
  [[nodiscard]] constexpr std::uint8_t wid() const {
    return static_cast<std::uint8_t>((raw >> VALUE_BITS) & (MAX_MEMBERS - 1));
  }
  [[nodiscard]] constexpr std::uint16_t value() const {
    return static_cast<std::uint16_t>(raw & ((std::uint64_t{1} << VALUE_BITS) - 1));
  }
  /** The (seq, wid) pair as one integer: the register's total order. */
  [[nodiscard]] constexpr std::uint64_t tag_bits() const { return raw >> VALUE_BITS; }
  constexpr auto operator<=>(const CasWord &) const = default;
};

/**
 * Message-plane wire value: (tag, value) packed WITHOUT padding, because
 * the primitive CAS compares all bytes -- a padding byte would make two
 * equal (tag, value) pairs compare unequal.
 */
template<typename T>
struct __attribute__((packed)) Stamped {
  std::uint64_t tag{0};// Tag::raw
  T value{};
};

namespace detail {

/**
 * The CAS-loop per-replica exit rule (the "obsolescence exit"): a replica
 * is done when our CAS swapped, OR when the word it reports already
 * carries a tag at least as new as the target's -- in both cases the
 * replica now stores >= target, which is all the quorum certificate
 * needs. This also catches our OWN earlier CAS whose reply was lost: the
 * retry observes tag == target and exits instead of looping.
 */
constexpr bool cas_done(bool swapped, std::uint64_t observed_tag_bits, std::uint64_t target_tag_bits) {
  return swapped || observed_tag_bits >= target_tag_bits;
}

/** Fast read iff a full quorum of the collected answers agrees on the max. */
constexpr bool fast_read_ok(std::size_t agree_on_max, std::size_t quorum) {
  return agree_on_max >= quorum;
}

}// namespace detail

enum class Plane : std::uint8_t { MESSAGE,
                                  ONE_SIDED };

template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "ABD register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "read() constructs the out value");

 public:
  AtomicRegister(commpass::Commpass &instance, const std::string &name, Plane plane) : m_plane(plane) {
    if (plane == Plane::ONE_SIDED) {
      if (sizeof(T) > CasWord::MAX_VALUE_BYTES) {
        throw std::runtime_error("ABD one-sided: value does not fit the CAS word (max 2 bytes)");
      }
      // cluster_size(), not the replica count: wids span EVERY node of the
      // cluster (clients mint tags too), so the 5-bit wid bounds all of them --
      // a 19-member split cluster (3 servers + 16 client processes) included.
      if (instance.cluster_size() > CasWord::MAX_MEMBERS) {
        throw std::runtime_error(ONE_SIDED_CLUSTER_CAP_MESSAGE);
      }
      m_word.emplace(instance.create_register<std::uint64_t>(name, {.mode = commpass::dsm::Mode::ONE_SIDED}));
    } else {
      m_blob.emplace(instance.create_register<Stamped<T>>(name, {.mode = commpass::dsm::Mode::MESSAGE}));
    }
  }

  // Move-only. A COPIED handle would fork m_last_seq: two handles sharing one
  // wid could then reuse a proposal seq across an aborted write, letting one
  // (seq, wid) tag name two different values -- the exact bug the monotone
  // floor below exists to prevent. \see write_with
  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;
  /**
   * A DEFAULTED move would have forked the floor exactly like a copy: moving a
   * std::optional leaves the SOURCE engaged (only its value is moved from), and
   * m_last_seq is a scalar that gets copied -- so the moved-from handle stayed
   * fully operational, with its own floor, over the same register and the same
   * wid. Two writers with one wid and two floors reuse a (seq, wid) tag for two
   * values, which is the linearizability bug the floor exists to prevent,
   * reached through a use-after-move instead of a copy. The source is therefore
   * emptied here, and every public operation refuses on an emptied handle.
   */
  AtomicRegister(AtomicRegister &&other) noexcept
      : m_plane(other.m_plane), m_fast_reads(other.m_fast_reads), m_last_seq(other.m_last_seq),
        m_blob(other.m_blob), m_word(other.m_word) {
    // Plain copies, not moves: the handles are trivially copyable, and the
    // resets below are what actually empty the source.
    other.m_blob.reset();
    other.m_word.reset();
  }

  /** The old AUTO convenience, rebuilt on the public capability predicates. */
  static AtomicRegister with_auto(commpass::Commpass &instance, const std::string &name) {
    const bool one_sided = sizeof(T) <= CasWord::MAX_VALUE_BYTES
        && instance.cluster_size() <= CasWord::MAX_MEMBERS && instance.one_sided_supported()
        && instance.one_sided_words_left() > 0;
    return AtomicRegister(instance, name, one_sided ? Plane::ONE_SIDED : Plane::MESSAGE);
  }

  /** \throws std::runtime_error if this handle was moved from. */
  [[nodiscard]] Plane plane() const {
    require_engaged();
    return m_plane;
  }
  /**
   * Reads that completed in one round trip (no write-back), per node.
   * \throws std::runtime_error if this handle was moved from.
   */
  [[nodiscard]] std::uint64_t fast_reads() const {
    require_engaged();
    return m_fast_reads;
  }

  [[nodiscard]] T read() {
    require_engaged();
    return *read_impl(std::nullopt);
  }
  [[nodiscard]] std::optional<T> read(std::chrono::milliseconds timeout) {
    require_engaged();
    return read_impl(timeout);
  }
  void write(const T &value) {
    require_engaged();
    (void) write_impl(value, std::nullopt);
  }
  bool write(const T &value, std::chrono::milliseconds timeout) {
    require_engaged();
    return write_impl(value, timeout);
  }

 private:
  /**
   * Every public operation's first act: a moved-from handle owns no register,
   * and reporting that is the only safe answer -- letting even plane() or
   * fast_reads() through would make a hollow handle look alive. \see the move
   * constructor.
   */
  void require_engaged() const {
    if (!m_blob && !m_word) {
      throw std::runtime_error("ABD register handle was moved from");
    }
  }

  Plane m_plane;
  std::uint64_t m_fast_reads{0};
  /** Monotone floor on this handle's proposals. \see write_with */
  std::uint64_t m_last_seq{0};
  std::optional<commpass::dsm::Register<Stamped<T>>> m_blob;
  std::optional<commpass::dsm::Register<std::uint64_t>> m_word;

  // -- the two packings behind one driver -----------------------------------
  struct BlobCodec {
    using W = Stamped<T>;
    static std::uint64_t tag_bits(const W &w) { return w.tag; }
    static std::uint64_t seq(const W &w) { return Tag{w.tag}.seq(); }
    static W make_target(std::uint64_t seq, std::uint16_t wid, const T &v) {
      return W{Tag::make(seq, wid).raw, v};
    }
    static T value(const W &w) { return w.value; }
  };
  struct WordCodec {
    using W = std::uint64_t;
    static std::uint64_t tag_bits(const W &w) { return CasWord{w}.tag_bits(); }
    static std::uint64_t seq(const W &w) { return CasWord{w}.seq(); }
    static W make_target(std::uint64_t seq, std::uint16_t wid, const T &v) {
      if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
        std::uint16_t bits = 0;
        std::memcpy(&bits, &v, sizeof(T));
        return CasWord::make(seq, static_cast<std::uint8_t>(wid), bits).raw;
      } else {
        throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
      }
    }
    static T value(const W &w) {
      if constexpr (sizeof(T) <= sizeof(std::uint16_t)) {
        T out{};
        const std::uint16_t bits = CasWord{w}.value();
        std::memcpy(&out, &bits, sizeof(T));
        return out;
      } else {
        throw std::logic_error("unreachable: the constructor rejects >2-byte one-sided values");
      }
    }
  };
  template<typename W>
  static bool words_equal(const W &a, const W &b) {
    return std::memcmp(&a, &b, sizeof(W)) == 0;// no padding: Stamped is packed
  }

  std::optional<T> read_impl(std::optional<std::chrono::milliseconds> t) {
    const Deadline d(t);
    return m_plane == Plane::MESSAGE ? read_with<BlobCodec>(*m_blob, d) : read_with<WordCodec>(*m_word, d);
  }
  bool write_impl(const T &v, std::optional<std::chrono::milliseconds> t) {
    const Deadline d(t);
    return m_plane == Plane::MESSAGE ? write_with<BlobCodec>(*m_blob, v, d) : write_with<WordCodec>(*m_word, v, d);
  }

  /** Phase 1: read every replica, wait for a quorum, collect what arrived. */
  template<typename Codec, typename Reg>
  bool query_phase(Reg &reg, std::vector<typename Codec::W> &seeds, std::uint64_t &have, const Deadline &d) {
    const std::size_t n = reg.replicas();
    auto b = reg.batch();
    for (std::size_t r = 0; r < n; ++r) {
      b.read(r);
    }
    if (!d.await(b, n / 2 + 1)) {
      return false;
    }
    for (std::size_t r = 0; r < n; ++r) {
      if (b.ok(r)) {
        seeds[r] = b.value(r);
        have |= std::uint64_t{1} << r;
      }
    }
    return true;
  }

  /**
   * Phase 2: install `target` at a quorum with per-replica CAS rounds,
   * seeded with phase 1's words. Each round CASes every not-yet-done
   * replica and waits only for as many answers as the quorum still needs
   * (never for all: a crashed replica must not block the round), then
   * harvests EVERY answer that did arrive.
   */
  template<typename Codec, typename Reg>
  bool install_phase(Reg &reg, const typename Codec::W &target, std::vector<typename Codec::W> &seeds,
                     std::uint64_t have, const Deadline &d) {
    const std::size_t n = reg.replicas();
    const std::size_t q = n / 2 + 1;
    const std::uint64_t target_bits = Codec::tag_bits(target);
    std::uint64_t done = 0;
    std::size_t done_count = 0;
    for (std::size_t r = 0; r < n; ++r) {// a seed already at/past the target needs no CAS
      if (((have >> r) & 1U) != 0 && Codec::tag_bits(seeds[r]) >= target_bits) {
        done |= std::uint64_t{1} << r;
        ++done_count;
      }
    }
    while (done_count < q) {
      if (d.expired()) {
        return false;
      }
      auto b = reg.batch();
      for (std::size_t r = 0; r < n; ++r) {
        if (((done >> r) & 1U) == 0) {
          // An unseeded rank (its phase-1 read never arrived) starts from a
          // default word; its first failed CAS teaches us the real one.
          b.cas(r, ((have >> r) & 1U) != 0 ? seeds[r] : typename Codec::W{}, target);
        }
      }
      if (!d.await(b, q - done_count)) {
        return false;
      }
      for (std::size_t r = 0; r < n; ++r) {
        if (((done >> r) & 1U) != 0 || !b.ok(r)) {
          continue;
        }
        const auto observed = b.value(r);// the bytes BEFORE any swap
        const auto expected = ((have >> r) & 1U) != 0 ? seeds[r] : typename Codec::W{};
        if (detail::cas_done(words_equal(observed, expected), Codec::tag_bits(observed), target_bits)) {
          done |= std::uint64_t{1} << r;
          ++done_count;
        } else {
          seeds[r] = observed;// lost to an OLDER tag: adopt what we saw, retry
          have |= std::uint64_t{1} << r;
        }
      }
    }
    return true;
  }

  template<typename Codec, typename Reg>
  std::optional<T> read_with(Reg &reg, const Deadline &d) {
    const std::size_t n = reg.replicas();
    const std::size_t q = n / 2 + 1;
    std::vector<typename Codec::W> seeds(n);
    std::uint64_t have = 0;
    if (!query_phase<Codec>(reg, seeds, have, d)) {
      return std::nullopt;
    }
    std::size_t best = 0;
    std::uint64_t best_bits = 0;
    std::size_t agree = 0;
    for (std::size_t r = 0; r < n; ++r) {
      if (((have >> r) & 1U) == 0) {
        continue;
      }
      const std::uint64_t bits = Codec::tag_bits(seeds[r]);
      if (agree == 0 || bits > best_bits) {
        best = r;
        best_bits = bits;
        agree = 1;
      } else if (bits == best_bits) {
        ++agree;
      }
    }
    const auto max_word = seeds[best];
    if (detail::fast_read_ok(agree, q)) {
      ++m_fast_reads;// the max is already durable at a quorum: 1 RTT
      return Codec::value(max_word);
    }
    if (!install_phase<Codec>(reg, max_word, seeds, have, d)) {
      return std::nullopt;// write-back: prevents new-old inversion
    }
    return Codec::value(max_word);
  }

  template<typename Codec, typename Reg>
  bool write_with(Reg &reg, const T &v, const Deadline &d) {
    const std::size_t n = reg.replicas();
    std::vector<typename Codec::W> seeds(n);
    std::uint64_t have = 0;
    if (!query_phase<Codec>(reg, seeds, have, d)) {
      return false;
    }
    std::uint64_t max_seq = 0;
    std::uint64_t best_bits = 0;
    bool any = false;
    for (std::size_t r = 0; r < n; ++r) {
      if (((have >> r) & 1U) == 0) {
        continue;
      }
      const std::uint64_t bits = Codec::tag_bits(seeds[r]);
      if (!any || bits > best_bits) {
        best_bits = bits;
        max_seq = Codec::seq(seeds[r]);
        any = true;
      }
    }
    // A writer must never propose the same seq TWICE, not even across an
    // attempt it gave up on: a write that timed out may have left (seq, wid)
    // at a replica the next query quorum misses, and reusing that seq for a
    // different value would make one tag name two values -- the obsolescence
    // exit would then retire the replica still holding the old bytes, and two
    // successive reads could return the old value then the new one with no
    // write in between. The query's max is therefore only a floor; the
    // handle's own last proposal is the other. (Reads are unaffected: their
    // write-back reissues the tag it FOUND with the value it found.)
    //
    // The floor is per-handle and in memory: a process restart resets it,
    // exactly like every other piece of state here -- the library persists
    // nothing.
    const std::uint64_t seq = std::max(max_seq, m_last_seq) + 1;
    m_last_seq = seq;
    // wid(), not self(): the tag needs an identity every node has, and a
    // CLIENT-role writer owns no replica rank at all.
    const auto target = Codec::make_target(seq, reg.wid(), v);
    return install_phase<Codec>(reg, target, seeds, have, d);
  }
};

}// namespace abd
