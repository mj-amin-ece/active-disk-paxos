// Tests for the two single-plane renditions of the ABD client: examples/protocols/abd_message_core.h and
// examples/protocols/abd_onesided_core.h. Each is the single-plane form of the driver in
// examples/protocols/abd_core.h, the canonical one with both planes. The three cores take the two decision rules,
// the word packing and the cluster gate's text from examples/protocols/abd_shared.h. Three things are pinned here.
//
// - First, under (1): the three cores' namespaces expose the shared rules, the shared word and the shared message.
// - Second, under (2): the message-plane rendition drives the real registers::Register correctly, on the same
//   single-node round trip abd_test.cpp runs against the canonical driver.
// - Third, under (3): the one-sided rendition's constructor gates fire in the right order. The shape gate comes
//   before any register is created, so it is the error a host with no RDMA at all gets.
//
// The protocol itself (schedules, linearizability) is covered once, against the canonical driver, in abd_test.cpp.
#include "abd_core.h"
#include "abd_message_core.h"
#include "abd_onesided_core.h"
#include "privilege.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>

// --- (1) the three cores expose the shared rules ---
// The three cores' namespaces name the two rules of abd_shared.h. So each comparison below sets one function
// against itself, over a grid of inputs. It holds while every core takes the shared rule. It would fail if a core
// defined a rule of its own that gave another result somewhere on the grid.

TEST(AbdSplitRules, ThreeRenditionsAgree) {
  // Tag bits on both sides of every comparison the rule can make. They are zero (a fresh replica), an older tag,
  // the target itself, a newer one, and the top of the 64-bit order, written as the complement of zero.
  static constexpr std::array<std::uint64_t, 6> BITS{0U, 1U, 41U, 42U, 43U, ~std::uint64_t{0}};
  for (const bool swapped : {false, true}) {
    for (const std::uint64_t observed : BITS) {
      for (const std::uint64_t target : BITS) {
        const bool canonical = abd::detail::cas_done(swapped, observed, target);
        EXPECT_EQ(canonical, abd_message::detail::cas_done(swapped, observed, target))
            << "swapped=" << swapped << " observed=" << observed << " target=" << target;
        EXPECT_EQ(canonical, abd_onesided::detail::cas_done(swapped, observed, target))
            << "swapped=" << swapped << " observed=" << observed << " target=" << target;
      }
    }
  }

  for (std::size_t agree = 0; agree <= 8; ++agree) {
    for (std::size_t quorum = 0; quorum <= 8; ++quorum) {
      const bool canonical = abd::detail::fast_read_ok(agree, quorum);
      EXPECT_EQ(canonical, abd_message::detail::fast_read_ok(agree, quorum))
          << "agree=" << agree << " quorum=" << quorum;
      EXPECT_EQ(canonical, abd_onesided::detail::fast_read_ok(agree, quorum))
          << "agree=" << agree << " quorum=" << quorum;
    }
  }
}

// The three cores keep a set of replica ranks as one bit each and name the two helpers of abd_shared.h for it. The
// literal expectations pin what the helpers say: bit `rank` of the mask, for the lowest rank and the highest. The
// canonical core's `ReplicaSet` is the same set behind two member functions.
TEST(AbdSplitRules, TheRankSetHelpersAreTheSharedOnes) {
  EXPECT_EQ(abd_shared::bit_of(0), 1U);
  EXPECT_EQ(abd_shared::bit_of(5), 32U);
  EXPECT_EQ(abd_shared::bit_of(63), std::uint64_t{1} << 63U);  // the highest rank's bit
  EXPECT_TRUE(abd_shared::in_set(0b101U, 0));
  EXPECT_FALSE(abd_shared::in_set(0b101U, 1));
  EXPECT_TRUE(abd_shared::in_set(0b101U, 2));
  EXPECT_TRUE(abd_shared::in_set(abd_shared::bit_of(63), 63));
  EXPECT_FALSE(abd_shared::in_set(abd_shared::bit_of(63), 62));

  // The top bit and every other bit below it: a mask in which no rank's result is its neighbour's.
  static constexpr std::uint64_t ALTERNATING = 0xAAAA'AAAA'AAAA'AAAAULL;
  abd::ReplicaSet set;
  for (std::size_t rank = 0; rank < 64; ++rank) {
    const bool canonical = abd::detail::in_set(ALTERNATING, rank);
    EXPECT_EQ(canonical, rank % 2 == 1) << "rank=" << rank;
    EXPECT_EQ(canonical, abd_message::detail::in_set(ALTERNATING, rank)) << "rank=" << rank;
    EXPECT_EQ(canonical, abd_onesided::detail::in_set(ALTERNATING, rank)) << "rank=" << rank;
    EXPECT_EQ(abd::detail::bit_of(rank), abd_message::detail::bit_of(rank)) << "rank=" << rank;
    EXPECT_EQ(abd::detail::bit_of(rank), abd_onesided::detail::bit_of(rank)) << "rank=" << rank;
    if (canonical) {
      set.add(rank);
    }
  }

  EXPECT_EQ(set.bits, ALTERNATING);
  EXPECT_EQ(set.count(), 32U);
  EXPECT_TRUE(set.has(63));
  EXPECT_FALSE(set.has(0));
}

// The one-sided core names the CasWord of abd_shared.h, as the canonical core does, so a comparison between the two
// sets one type against itself. The literal expectations are what pin the packing: the accessors, the field widths,
// the caps and the wid mask.
TEST(AbdSplitRules, CasWordPacksLikeTheCanonicalOne) {
  const auto mine = abd_onesided::CasWord::make(0x0abc'def0'123ULL, 0xa, 0x55aa);
  const auto canonical = abd::CasWord::make(0x0abc'def0'123ULL, 0xa, 0x55aa);
  EXPECT_EQ(mine.raw, canonical.raw);
  EXPECT_EQ(mine.tag_bits(), canonical.tag_bits());

  // Every accessor too, not just the packed word: the raw bits could be right and still be sliced apart wrongly on
  // the way out.
  EXPECT_EQ(mine.seq(), canonical.seq());
  EXPECT_EQ(mine.wid(), canonical.wid());
  EXPECT_EQ(mine.value(), canonical.value());
  EXPECT_EQ(mine.seq(), 0x0abc'def0'123ULL);
  EXPECT_EQ(mine.value(), 0x55aaU);
  EXPECT_EQ(abd_onesided::CasWord::MAX_VALUE_BYTES, abd::CasWord::MAX_VALUE_BYTES);
  EXPECT_EQ(abd_onesided::CasWord::MAX_MEMBERS, abd::CasWord::MAX_MEMBERS);

  // The field widths, not just the derived caps: a word that kept MAX_MEMBERS but split the remaining bits
  // differently would order the same register differently.
  EXPECT_EQ(abd_onesided::CasWord::SEQ_BITS, abd::CasWord::SEQ_BITS);
  EXPECT_EQ(abd_onesided::CasWord::WID_BITS, abd::CasWord::WID_BITS);
  EXPECT_EQ(abd_onesided::CasWord::VALUE_BITS, abd::CasWord::VALUE_BITS);
  EXPECT_EQ(abd::CasWord::MAX_MEMBERS, 32U);  // the 5-bit wid

  // The top of every field: the widest wid a 32-member cluster can mint, over the widest seq the 43-bit field holds.
  static constexpr std::uint64_t MAX_SEQ = (std::uint64_t{1} << abd::CasWord::SEQ_BITS) - 1;
  EXPECT_EQ(abd_onesided::CasWord::make(MAX_SEQ, 31, 0xffff).raw, abd::CasWord::make(MAX_SEQ, 31, 0xffff).raw);
  EXPECT_EQ(abd_onesided::CasWord::make(1, 31, 0).wid(), abd::CasWord::make(1, 31, 0).wid());
  EXPECT_EQ(abd_onesided::CasWord::make(MAX_SEQ, 31, 0xffff).seq(), MAX_SEQ);
  EXPECT_EQ(abd_onesided::CasWord::make(MAX_SEQ, 31, 0xffff).value(), 0xffffU);

  // The wid mask: 32 is one past the 5-bit field, and make() masks it instead of letting the stray bit ride up into
  // the seq field. It is defense in depth behind the constructor's cluster gate. Without the mask the stray bit would
  // land on the seq's lowest bit: a seq of 2 would read back as 3, and tags would be minted out of order. The seq
  // here is even on purpose: an odd one already has that bit set and would read back the same either way.
  EXPECT_EQ(abd::CasWord::make(2, 32, 0).seq(), 2U);
  EXPECT_EQ(abd_onesided::CasWord::make(2, 32, 0).seq(), 2U);
  EXPECT_EQ(abd::CasWord::make(2, 32, 0).wid(), 0U);
  EXPECT_EQ(abd_onesided::CasWord::make(2, 32, 0).raw, abd::CasWord::make(2, 32, 0).raw);
}

// The cluster gate's text. A 33-member cluster is the one input that fires the gate, and no unit rig can build
// one, because discovery waits for every peer's answer. So the text is pinned here instead, verbatim: it is what a
// reader who hits the throw greps for. Both cores name the one message of abd_shared.h.
TEST(AbdSplitRules, ClusterCapMessageIsTheSameInBothCores) {
  const std::string expected = "ABD one-sided: clusters cap at 32 members (5-bit wid)";
  EXPECT_EQ(std::string(abd::ONE_SIDED_CLUSTER_CAP_TEXT), expected);
  EXPECT_EQ(std::string(abd_onesided::ONE_SIDED_CLUSTER_CAP_TEXT), expected);
}

// --- (2) the message rendition over the real primitives ---
// The mirror of AbdDriver.SingleNodeReadsBackItsWrites, on the degenerate single-node cluster. There n = 1 and
// quorum = 1, and every primitive is served from this node's slot without a wire. It is the one setup that notices
// a driver misusing the batch API or mispacking its wire value. It skips where binding a socket to a device needs
// root, the convention of RegisterCreate.SingleNodeServesItsOwnSlots.
TEST(AbdSplitMessage, SingleNodeReadsBackItsWrites) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  abd_message::AtomicRegister<std::uint16_t> handle(instance, "abd-msg");
  EXPECT_EQ(handle.read(), 0U);  // a fresh register: unanimous, so fast
  EXPECT_EQ(handle.fast_reads(), 1U);
  handle.write(7);
  EXPECT_EQ(handle.read(), 7U);
  handle.write(9);
  EXPECT_EQ(handle.read(), 9U);
  EXPECT_EQ(handle.fast_reads(), 3U);  // n == 1: this node is the quorum

  // The deadline overloads take the same path and cannot expire here.
  const auto value = handle.read(std::chrono::milliseconds(50));
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 9U);
  EXPECT_TRUE(handle.write(11, std::chrono::milliseconds(50)));
  EXPECT_EQ(handle.read(), 11U);

  // Registers stay independent, here as in the canonical driver.
  abd_message::AtomicRegister<std::uint16_t> other(instance, "abd-msg2");
  EXPECT_EQ(other.read(), 0U);
  EXPECT_EQ(handle.read(), 11U);
}

TEST(AbdSplitMessage, MovedFromHandleIsInert) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const std::string moved_from = "ABD register handle was moved from";
  auto instance = commpass::Commpass::init("lo");
  abd_message::AtomicRegister<std::uint16_t> source(instance, "abd-msg-move");
  source.write(3);
  ASSERT_EQ(source.read(), 3U);

  abd_message::AtomicRegister<std::uint16_t> moved(std::move(source));
  // The destination owns the register outright: it sees what the source wrote and keeps writing over it (its
  // proposal floor came across with it).
  EXPECT_EQ(moved.read(), 3U);
  moved.write(4);
  EXPECT_EQ(moved.read(), 4U);
  moved.write(5);
  EXPECT_EQ(moved.read(), 5U);
  EXPECT_GT(moved.fast_reads(), 0U);

  // The source is hollow: every operation throws `std::runtime_error` with the one message.
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the point of the test
  try {
    source.write(6);
    FAIL() << "a write through a moved-from handle must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), moved_from) << "got: " << error.what();
  }
  try {
    (void) source.read();
    FAIL() << "a read through a moved-from handle must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), moved_from) << "got: " << error.what();
  }

  EXPECT_THROW((void) source.read(std::chrono::milliseconds(50)), std::runtime_error);
  EXPECT_THROW((void) source.write(6, std::chrono::milliseconds(50)), std::runtime_error);
  EXPECT_THROW((void) source.fast_reads(), std::runtime_error);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // The refusals cost the register nothing: the live handle still round-trips.
  EXPECT_EQ(moved.read(), 5U);
}

// --- (3) the one-sided rendition's constructor gates ---
// The plane itself needs RDMA, so the driver cannot be exercised here. Its constructor can: a single-node instance
// has no backend at all. That is the harshest possible one-sided host and therefore the sharpest test that the
// gates fire, and that the shape gate fires first.
TEST(AbdSplitOneSided, ConstructorGatesWithoutRdma) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  auto instance = commpass::Commpass::init("lo");

  // A 4-byte value never fits CasWord's 16 value bits. That is a property of this packing, not of the host, so
  // it must be reported before the library is asked for a register. Otherwise the error on a laptop would be the
  // true but useless "the backend has no one-sided plane".
  try {
    const abd_onesided::AtomicRegister<std::uint32_t> too_wide(instance, "abd-os-wide");
    FAIL() << "a 4-byte value must be rejected by the CasWord shape gate";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), "ABD one-sided: value does not fit the CAS word (max 2 bytes)")
        << "got: " << error.what();
  }

  // A fitting value clears the shape gates and reaches create_register, which throws `ConfigError`
  // (`plane-unsupported`) on a node with no RDMA backend. The message is the library's, and that is the point: the
  // example does not restate the hardware rules.
  try {
    const abd_onesided::AtomicRegister<std::uint16_t> unsupported(instance, "abd-os");
    FAIL() << "a one-sided register must be refused without an RDMA backend";
  } catch (const std::runtime_error &error) {
    EXPECT_NE(std::string(error.what()).find("the backend has no one-sided plane"), std::string::npos)
        << "got: " << error.what();
  }

  // Neither throw consumed a register name: the failed shape gate created nothing, so the same name is still free. A
  // duplicate would throw "register already exists" instead of a message-plane success.
  abd_message::AtomicRegister<std::uint16_t> reuse(instance, "abd-os-wide");
  EXPECT_EQ(reuse.read(), 0U);
}
