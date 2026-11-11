// FNV-1a has one home. The 32-bit hash of the payload tag, the XDP compiler's 64-bit cache key and the multicast
// group's four bytes all use its constants. The authors' test vectors (Fowler, Noll, Vo) pin both widths.
#include "utils/fnv.h"

#include <gtest/gtest.h>

using commpass::utils::fnv1a_32;
using commpass::utils::fnv1a_64;

TEST(Fnv, TheThirtyTwoBitHashOfAIsItsPublishedValue) {
  EXPECT_EQ(fnv1a_32("a"), 0xe40c292cU);
  EXPECT_EQ(fnv1a_32(""), commpass::utils::FNV1A_32_OFFSET_BASIS) << "no byte mixed in: the offset basis";
}

TEST(Fnv, TheSixtyFourBitHashOfAIsItsPublishedValue) {
  EXPECT_EQ(fnv1a_64("a"), 0xaf63dc4c8601ec8cULL);
  EXPECT_EQ(fnv1a_64(""), commpass::utils::FNV1A_64_OFFSET_BASIS);
}

TEST(Fnv, OneStepIsOneByteXoredThenMultiplied) {
  // The "1a" order: xor first, then the prime; a byte at a time is how the multicast group hashes its endpoints.
  std::uint32_t hash = commpass::utils::FNV1A_32_OFFSET_BASIS;
  hash = fnv1a_32(hash, static_cast<std::uint8_t>('a'));
  EXPECT_EQ(hash, fnv1a_32("a"));
}
