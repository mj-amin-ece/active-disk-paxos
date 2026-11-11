#include "backends/afxdp/umem.h"

#include <gtest/gtest.h>

using commpass::backends::afxdp::Umem;

// A TX completion carries the descriptor's address, which for an echoed
// receive frame points past the RX headroom. The free pool holds frame bases,
// so every address that comes back is masked to its frame. The completion is
// the sole return path of an echoed frame, and an unmasked address would fill
// the pool with offset addresses.
TEST(UmemFrame, FrameBaseMasksTheHeadroom) {
  // The eighth frame starts seven frame sizes into the pool, and 256 is an offset inside its headroom.
  EXPECT_EQ(Umem::frame_base((7 * Umem::DEFAULT_FRAME_SIZE) + 256), 7 * Umem::DEFAULT_FRAME_SIZE);
  EXPECT_EQ(Umem::frame_base(std::uint64_t{7} * Umem::DEFAULT_FRAME_SIZE), std::uint64_t{7} * Umem::DEFAULT_FRAME_SIZE);
  EXPECT_EQ(Umem::frame_base(0), 0U);
  EXPECT_EQ(Umem::frame_base(Umem::DEFAULT_FRAME_SIZE - 1), 0U);
}
