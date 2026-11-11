#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>

/*
 * What the three CAS-ABD cores share (the programs' layer). First the two wire values: `CasWord`, the packing of the
 * one-sided word, and `Stamped`, the message plane's value. Then the two rules of the algorithm that are the same in
 * every rendition: the exit of the CAS loop and the fast read. Last the two helpers over a set of replica ranks kept
 * as one bit each. The unified core (`abd_core.h`) and the two single-plane cores bring these names into their own
 * namespaces. Each core still reads top to bottom, with one small header beside it. The paper's short program
 * (`examples/clean/c_abd.h`) includes no header of the examples by design, so it keeps copies of its own.
 * `examples/clean/tests/clean_abd_test.cpp` pins those copies against these.
 */

namespace abd_shared {

/**
 * The message of the error the one-sided constructors throw for a cluster of more than 32 members. The test
 * `AbdSplitRules.ClusterCapMessageIsTheSameInBothCores` pins the text, because no unit test can build the 33-member
 * cluster that triggers the throw.
 */
inline constexpr const char *ONE_SIDED_CLUSTER_CAP_TEXT = "ABD one-sided: clusters cap at 32 members (5-bit wid)";

/**
 * One-sided packing: [seq:43 | wid:5 | value:16] in one 8-byte CAS word. The layout is ABD's choice for the raw word
 * the library hands out, which is why it lives here. It caps one-sided values at 2 bytes and one-sided clusters at 32
 * writers. Other algorithms may pack differently. The 43-bit seq still budgets ~8.8 x 10^12 proposals per writer.
 */
struct CasWord {
  static constexpr unsigned SEQ_BITS = 43;
  static constexpr unsigned WID_BITS = 5;
  static constexpr unsigned VALUE_BITS = 16;
  static constexpr unsigned BITS_PER_BYTE = 8;
  static constexpr std::size_t MAX_VALUE_BYTES = VALUE_BITS / BITS_PER_BYTE;

  /**
   * The size of the wid space. The 5-bit field bounds every node of the cluster whatever its role, not only the nodes
   * hosting a replica: clients mint tags under their own wid too. The constant counts members, not replicas: the gate
   * that checks it reads `cluster_size()`, and its message says members.
   */
  static constexpr std::size_t MAX_MEMBERS = std::size_t{1} << WID_BITS;  // two to the power of WID_BITS
  static_assert(SEQ_BITS + WID_BITS + VALUE_BITS == 64, "CasWord layout must fill the 8-byte CAS word");

  std::uint64_t raw{0};

  /** The word of (seq, wid, value): seq in the top 43 bits, wid in the 5 below it, the value in the low 16. */
  [[nodiscard]] static constexpr CasWord make(std::uint64_t seq, std::uint8_t wid, std::uint16_t value) {
    // The wid is masked as defense in depth: it only keeps a stray wid out of the seq field. The real bound is the
    // constructor's cluster gate.
    return CasWord{(seq << (WID_BITS + VALUE_BITS)) | ((std::uint64_t{wid} & (MAX_MEMBERS - 1)) << VALUE_BITS) | value};
  }

  /** The proposal sequence: the top 43 bits. */
  [[nodiscard]] constexpr std::uint64_t seq() const { return raw >> (WID_BITS + VALUE_BITS); }

  /** The writer id: the 5 bits above the value. */
  [[nodiscard]] constexpr std::uint8_t wid() const {
    return static_cast<std::uint8_t>((raw >> VALUE_BITS) & (MAX_MEMBERS - 1));
  }

  /** The value: the low 16 bits. */
  [[nodiscard]] constexpr std::uint16_t value() const {
    return static_cast<std::uint16_t>(raw & ((std::uint64_t{1} << VALUE_BITS) - 1));
  }

  /** The (seq, wid) pair as one integer: the register's total order. */
  [[nodiscard]] constexpr std::uint64_t tag_bits() const { return raw >> VALUE_BITS; }

  constexpr auto operator<=>(const CasWord &) const = default;
};

/**
 * Message-plane wire value: (tag, value) packed without padding, because the primitive CAS compares all bytes. A
 * padding byte would make two equal (tag, value) pairs compare unequal.
 */
template<typename T>
struct __attribute__((packed)) Stamped {
  std::uint64_t tag{0};  ///< the raw bits of the tag (`Tag::raw`)
  T value{};
};

/**
 * The CAS loop's exit rule for one replica (the "obsolescence exit"). A replica is done when our CAS swapped, or when
 * the word it reports already carries a tag at least as new as the target's. In both cases the replica now stores a
 * tag at or past the target, which is all the quorum certificate needs. The rule also catches our own earlier CAS
 * whose reply was lost: the retry observes the target's tag and exits instead of looping.
 */
constexpr bool cas_done(bool swapped, std::uint64_t observed_tag_bits, std::uint64_t target_tag_bits) {
  return swapped || observed_tag_bits >= target_tag_bits;
}

/** Whether a read is a fast read: a full quorum of the collected answers agrees on the newest tag. */
constexpr bool fast_read_ok(std::size_t agree_on_max, std::size_t quorum) {
  return agree_on_max >= quorum;
}

/**
 * Whether `rank` is in the set of replica ranks `mask` holds, one bit each: bit `rank` is set. A rank is below 64, the
 * width of the mask, and far above any cluster the examples run.
 */
constexpr bool in_set(std::uint64_t mask, std::size_t rank) {
  return ((mask >> rank) & 1U) != 0;
}

/** The set holding `rank` alone: its one bit. */
constexpr std::uint64_t bit_of(std::size_t rank) {
  return std::uint64_t{1} << rank;
}

}  // namespace abd_shared
