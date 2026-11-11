// The arena's geometry: the slot size and the three pool sizes as one value every backend reads. Its defaults are
// the arena's constants, and the stride is the cache-line multiple above the slot. A mismatch between two nodes is
// named field by field.
#include "mem/arena_geometry.h"
#include "mem/buffered_arena.h"

#include <gtest/gtest.h>
#include <string>

using commpass::mem::ArenaGeometry;
using commpass::mem::BufferedArena;

TEST(ArenaGeometry, TheDefaultsAreTheConstants) {
  const ArenaGeometry geometry{};
  EXPECT_EQ(geometry.slot_bytes, static_cast<std::size_t>(BufferedArena::BUFFER_SIZE));
  EXPECT_EQ(geometry.receive_slots, static_cast<std::size_t>(BufferedArena::RECEIVE_BUFFERS));
  EXPECT_EQ(geometry.send_slots, static_cast<std::size_t>(BufferedArena::SEND_BUFFERS));
  EXPECT_EQ(geometry.landing_slots, static_cast<std::size_t>(BufferedArena::LANDING_BUFFERS));
}

TEST(ArenaGeometry, TheStrideIsTheCacheLineMultipleAboveTheSlot) {
  static_assert(commpass::mem::stride_of(1500) == 1536);
  static_assert(commpass::mem::stride_of(4096) == 4096);
  static_assert(commpass::mem::stride_of(64) == 64);
  static_assert(commpass::mem::stride_of(1) == 64);
  EXPECT_EQ(commpass::mem::stride_of(1500), static_cast<std::size_t>(BufferedArena::SLOT_STRIDE));
}

// The RDMA backend refuses a peer whose geometry differs with `ConfigError` (`peer-record`). Its message carries this
// text: every field that differs, with both values.
TEST(ArenaGeometry, AMismatchIsNamedFieldByField) {
  const ArenaGeometry here{};
  ArenaGeometry there{};
  EXPECT_EQ(commpass::mem::mismatch(here, there), "");

  there.slot_bytes = 4096;
  there.landing_slots = 32;
  const std::string named = commpass::mem::mismatch(here, there);
  EXPECT_NE(named.find("slot_bytes 1500 here, 4096 there"), std::string::npos) << named;
  EXPECT_NE(named.find("landing_slots 16 here, 32 there"), std::string::npos) << named;
  EXPECT_EQ(named.find("receive_slots"), std::string::npos) << "an equal field is not named: " << named;
}
