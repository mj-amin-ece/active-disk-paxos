#include "meta/payload_tag.h"

#include <cstdint>
#include <gtest/gtest.h>

namespace demo {
struct Ping {
  std::uint64_t counter;
};

struct Pong {
  std::uint64_t counter;
};

struct Pinned {
  int field;
};
}  // namespace demo

template<>
struct commpass::meta::payload_tag<demo::Pinned> {
  static constexpr std::uint16_t value = 0xBEEF;
};

using namespace commpass;

// The tag is a hash of the type's name: stable across runs and nodes (one compiler, one tree), different for two
// types of one size.
TEST(PayloadTag, TwoTypesOfOneSizeHaveDifferentTags) {
  static_assert(sizeof(demo::Ping) == sizeof(demo::Pong));
  EXPECT_NE(meta::tag_of<demo::Ping>(), meta::tag_of<demo::Pong>());
  EXPECT_EQ(meta::tag_of<demo::Ping>(), meta::tag_of<const demo::Ping &>()) << "cvref-insensitive";
}

TEST(PayloadTag, TheNameIsTheTypesName) {
  EXPECT_EQ(meta::type_name<demo::Ping>(), "demo::Ping");
  EXPECT_EQ(meta::type_name<int>(), "int");
}

TEST(PayloadTag, ASpecialisationOverridesTheHash) {
  EXPECT_EQ(meta::tag_of<demo::Pinned>(), 0xBEEF);
}

TEST(PayloadTag, Fnv16IsTheFoldedFnv1a32) {
  // FNV-1a 32 of "a" is 0xE40C292C; folded: 0xE40C ^ 0x292C = 0xCD20
  EXPECT_EQ(meta::fnv16("a"), 0xCD20);
  constexpr auto at_compile_time = meta::fnv16("demo::Ping");
  EXPECT_EQ(meta::tag_of<demo::Ping>(), at_compile_time);
}
