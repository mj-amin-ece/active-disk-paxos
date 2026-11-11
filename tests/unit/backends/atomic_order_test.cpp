#include "backends/rdma/atomic_order.h"

#include <gtest/gtest.h>
#include <optional>

using namespace commpass::backends::rdma;

// The operand byte order is not assumed from one device: a probing CAS at
// construction decides it from the responder's answer.
TEST(AtomicOrder, TheProbeReadsTheResponderAnswer) {
  constexpr std::uint64_t sent = 0x0102030405060708ULL;
  EXPECT_EQ(atomic_byte_order(sent, sent), AtomicByteOrder::IDENTITY);
  EXPECT_EQ(atomic_byte_order(sent, 0x0807060504030201ULL), AtomicByteOrder::SWAPPED);
  EXPECT_EQ(atomic_byte_order(sent, 0), std::nullopt);
}

TEST(AtomicOrder, TheShimsFollowTheDecision) {
  constexpr std::uint64_t value = 0x0102030405060708ULL;
  EXPECT_EQ(to_device(value, AtomicByteOrder::IDENTITY), value);
  EXPECT_EQ(to_device(value, AtomicByteOrder::SWAPPED), 0x0807060504030201ULL);
  EXPECT_EQ(from_device(to_device(value, AtomicByteOrder::SWAPPED), AtomicByteOrder::SWAPPED), value);
  EXPECT_EQ(from_device(value, AtomicByteOrder::IDENTITY), value);
}
