#include "mem/arena_geometry.h"
#include "mem/buffered_arena.h"
#include "utils/error.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <iterator>
#include <random>
#include <set>
#include <stdexcept>

using commpass::mem::BufferedArena;
using Type = BufferedArena::BufferType;

// find_buffer decodes the area from the pool sizes. A decode as idx / RECEIVE_BUFFERS is right only while the pools
// are equal. Pools of 8, 4 and 2 make it wrong from the first SEND slot on: 8 / 4096 is 0, so every slot would read
// as RECEIVE.
TEST(BufferedArena, FindBufferDecodesUnequalPools) {
  BufferedArena arena(8, 4, 2);
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::RECEIVE>(0)), std::make_pair(Type::RECEIVE, std::size_t{0}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::RECEIVE>(7)), std::make_pair(Type::RECEIVE, std::size_t{7}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::SEND>(0)), std::make_pair(Type::SEND, std::size_t{0}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::SEND>(3)), std::make_pair(Type::SEND, std::size_t{3}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::LANDING>(0)), std::make_pair(Type::LANDING, std::size_t{0}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::LANDING>(1)), std::make_pair(Type::LANDING, std::size_t{1}));
}

TEST(BufferedArena, TheDefaultPoolsAreTheConstants) {
  BufferedArena arena;
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::LANDING>(BufferedArena::LANDING_BUFFERS - 1)),
            std::make_pair(Type::LANDING, std::size_t{BufferedArena::LANDING_BUFFERS - 1}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::SEND>(0)), std::make_pair(Type::SEND, std::size_t{0}));
}

TEST(BufferedArena, AForeignBufferIsRefusedByName) {
  BufferedArena arena(2, 2, 2);
  std::array<std::uint8_t, 16> elsewhere{};
  EXPECT_THROW((void) arena.find_buffer(commpass::mem::ViewBuffer(elsewhere.data(), elsewhere.size())),
               commpass::LogicError);
}

// A zero pool is a legal arena: a UDP instance needs no landing slots. It gives an empty area, not a division by
// zero in the split that builds it.
TEST(BufferedArena, AZeroPoolIsAnEmptyArea) {
  BufferedArena arena(4, 4, 0);
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::SEND>(3)), std::make_pair(Type::SEND, std::size_t{3}));
  EXPECT_THROW((void) arena.first_available<Type::LANDING>(), commpass::ConfigError);
  EXPECT_THROW((void) arena.buffer<Type::LANDING>(0), commpass::LogicError);
}

// The slot bookkeeping is a free list, so acquiring any index, releasing and first_available are O(1). A released
// slot is handed out again first (a stack: cache-warm).
TEST(BufferedArena, FirstAvailableIsTheMostRecentlyReleasedSlot) {
  BufferedArena arena(8, 4, 2);
  const std::size_t first = arena.first_available<Type::SEND>();
  arena.acquire<Type::SEND>(first);
  const std::size_t second = arena.first_available<Type::SEND>();
  EXPECT_NE(first, second);
  arena.acquire<Type::SEND>(second);
  const std::size_t third = arena.first_available<Type::SEND>();
  arena.acquire<Type::SEND>(third);

  // Released in the order first, third: a stack hands out the third slot first. A scan of the indices would hand
  // out the first (the lowest free index) and never notice.
  arena.release<Type::SEND>(first);
  arena.release<Type::SEND>(third);
  EXPECT_EQ(arena.first_available<Type::SEND>(), third)
      << "the most recently released slot is handed out first (a stack, cache-warm)";
  EXPECT_EQ(arena.free_count<Type::SEND>(), 3U);

  arena.acquire<Type::SEND>(third);
  EXPECT_EQ(arena.first_available<Type::SEND>(), first);
  EXPECT_EQ(arena.free_count<Type::SEND>(), 2U);
}

TEST(BufferedArena, AcquiringASpecificSlotUnlinksIt) {
  BufferedArena arena(8, 4, 2);
  arena.acquire<Type::RECEIVE>(5);  // the receive path's re-acquire of a specific slot
  for (int slot = 0; slot < 7; ++slot) {
    arena.acquire<Type::RECEIVE>(arena.first_available<Type::RECEIVE>());  // the other seven
  }

  EXPECT_EQ(arena.free_count<Type::RECEIVE>(), 0U);
  EXPECT_THROW((void) arena.first_available<Type::RECEIVE>(), commpass::ConfigError);
  try {
    (void) arena.first_available<Type::RECEIVE>();
  } catch (const commpass::ConfigError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::CAPACITY);
  }
}

TEST(BufferedArena, DoubleAcquireAndDoubleReleaseAreRefusedByCode) {
  BufferedArena arena(8, 4, 2);
  arena.acquire<Type::SEND>(1);
  try {
    arena.acquire<Type::SEND>(1);
    FAIL() << "acquired twice";
  } catch (const commpass::LogicError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::SLOT_STATE);
  }

  arena.release<Type::SEND>(1);
  try {
    arena.release<Type::SEND>(1);
    FAIL() << "released twice";
  } catch (const commpass::LogicError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::SLOT_STATE);
  }
}

TEST(BufferedArena, ARandomAcquireReleaseSequenceKeepsEverySlotReachableOnce) {
  BufferedArena arena(64, 1, 1);
  // A fixed seed, so a failure repeats.
  // NOLINTNEXTLINE(bugprone-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
  std::mt19937 generator(7);
  std::set<std::size_t> held;

  for (int step = 0; step < 10000; ++step) {
    if (held.size() < 64 && (held.empty() || generator() % 2 == 0)) {
      const std::size_t slot = arena.first_available<Type::RECEIVE>();
      ASSERT_FALSE(held.contains(slot)) << "a held slot was handed out again";
      arena.acquire<Type::RECEIVE>(slot);
      held.insert(slot);
    } else {
      auto chosen = held.begin();
      std::advance(chosen, static_cast<long>(generator() % held.size()));
      arena.release<Type::RECEIVE>(*chosen);
      held.erase(chosen);
    }
    ASSERT_EQ(arena.free_count<Type::RECEIVE>(), 64 - held.size());
  }

  // With everything released, the arena must hand out each of its 64 slots exactly once.
  for (const std::size_t slot : held) {
    arena.release<Type::RECEIVE>(slot);
  }
  std::set<std::size_t> seen;
  for (int slot = 0; slot < 64; ++slot) {
    const std::size_t available = arena.first_available<Type::RECEIVE>();
    EXPECT_TRUE(seen.insert(available).second);
    arena.acquire<Type::RECEIVE>(available);
  }
  EXPECT_EQ(seen.size(), 64U) << "a slot was lost";
}

// The three areas are contiguous and in order. The RDMA backend can then register the receive and send areas as
// one region with local access only, and the landing area as the region peers may write.
TEST(BufferedArena, AreaBytesAreContiguousAndInOrder) {
  BufferedArena arena(8, 4, 2);
  const auto receive = arena.area_bytes(Type::RECEIVE);
  const auto send = arena.area_bytes(Type::SEND);
  const auto landing = arena.area_bytes(Type::LANDING);

  // An area is its slots on their stride, the padding included.
  EXPECT_EQ(receive.size(), 8U * BufferedArena::SLOT_STRIDE);
  EXPECT_EQ(send.data(), receive.data() + receive.size());
  EXPECT_EQ(landing.data(), send.data() + send.size());
  EXPECT_EQ(landing.size(), 2U * BufferedArena::SLOT_STRIDE);
  EXPECT_EQ(receive.data(), arena.data());
}

// available() checks its range like buffer(), acquire() and release() do, so it cannot read past the area.
TEST(BufferedArena, AvailableChecksTheRange) {
  BufferedArena arena(4, 4, 0);
  EXPECT_TRUE(arena.available<Type::SEND>(3));
  try {
    (void) arena.available<Type::SEND>(4);
    FAIL() << "past the area";
  } catch (const commpass::LogicError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::OUT_OF_RANGE);
  }
}

// The third area is where a peer's one-sided write lands.
TEST(BufferedArena, TheThirdAreaIsTheLandingArea) {
  EXPECT_EQ(static_cast<int>(BufferedArena::BufferType::LANDING), 2);
  EXPECT_EQ(BufferedArena::LANDING_BUFFERS, 16);
}

// A slot is 1500 usable bytes on a 1536-byte stride, so every slot starts on a cache line. A payload at an
// eight-byte offset is then aligned for an eight-byte type. On a 1500-byte stride the odd slots would be four bytes
// off, which UBSan reports. The lookup decodes the stride, and the area's span covers it.
TEST(BufferedArena, EverySlotStartsOnACacheLine) {
  BufferedArena arena(4, 4, 4);
  for (int slot = 0; slot < 4; ++slot) {
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(arena.buffer<Type::RECEIVE>(slot).data()) % 64, 0U)
        << "receive slot " << slot;
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(arena.buffer<Type::LANDING>(slot).data()) % 64, 0U)
        << "landing slot " << slot;
    EXPECT_EQ(arena.buffer<Type::SEND>(slot).size(), static_cast<std::size_t>(BufferedArena::BUFFER_SIZE));
  }

  EXPECT_EQ(arena.buffer<Type::SEND>(1).data() - arena.buffer<Type::SEND>(0).data(), BufferedArena::SLOT_STRIDE);
  EXPECT_EQ(BufferedArena::SLOT_STRIDE % 64, 0);
  EXPECT_GE(BufferedArena::SLOT_STRIDE, BufferedArena::BUFFER_SIZE);

  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::LANDING>(3)), std::make_pair(Type::LANDING, std::size_t{3}));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::RECEIVE>(3).slice(0, 16)),
            std::make_pair(Type::RECEIVE, std::size_t{3}));
}

// The arena is built from a geometry: the default one gives the layout of the constants, a 4096-byte one lays its
// slots on a 4096-byte stride.
TEST(BufferedArena, TheDefaultGeometryIsTheConstants) {
  const BufferedArena arena;
  EXPECT_EQ(arena.geometry(), commpass::mem::ArenaGeometry{});
  EXPECT_EQ(arena.slot_bytes(), 1500U);
  EXPECT_EQ(arena.stride(), 1536U);
  EXPECT_EQ(arena.receive_slots(), 4096U);
  EXPECT_EQ(arena.send_slots(), 2048U);
  EXPECT_EQ(arena.landing_slots(), 16U);
  EXPECT_EQ(arena.size(), (4096U + 2048U + 16U) * 1536U);  // every slot of the three pools, one stride each
}

TEST(BufferedArena, AGeometryOfFourKilobyteSlotsLaysSlotsOnItsStride) {
  const BufferedArena arena(
      commpass::mem::ArenaGeometry{.slot_bytes = 4096, .receive_slots = 8, .send_slots = 4, .landing_slots = 2});
  EXPECT_EQ(arena.stride(), 4096U);
  EXPECT_EQ(arena.size(), 14U * 4096U);  // 8 + 4 + 2 slots, one stride each

  for (std::size_t slot = 0; slot < 8; ++slot) {
    EXPECT_EQ(arena.buffer<Type::RECEIVE>(slot).data(), arena.data() + (slot * 4096U));
    EXPECT_EQ(arena.buffer<Type::RECEIVE>(slot).size(), 4096U);
  }

  EXPECT_EQ(arena.buffer<Type::SEND>(0).data(), arena.data() + (std::size_t{8} * 4096U));
  EXPECT_EQ(arena.buffer<Type::LANDING>(1).data(), arena.data() + (std::size_t{13} * 4096U));
  EXPECT_EQ(arena.find_buffer(arena.buffer<Type::LANDING>(1)), (std::pair<Type, std::size_t>{Type::LANDING, 1}));
}
