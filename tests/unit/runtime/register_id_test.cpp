#include "meta/payload_tag.h"
#include "runtime/registers/message.h"

#include <gtest/gtest.h>
#include <string>

using namespace commpass;

// The id on the wire is the name's hash, so two nodes that created their
// registers in different orders still pair the same register.
TEST(RegisterId, IsTheHashOfTheName) {
  EXPECT_EQ(registers::register_id("counter"), meta::fnv16("counter"));
  EXPECT_NE(registers::register_id("counter"), registers::register_id("lock"));
}

// A second name with the same hash in one process throws `ConfigError` (`register-tag-collision`) at its creation.
// This test shows that such a name exists. It is found by search, so the test does not depend on a hand-picked pair.
TEST(RegisterId, ACollidingNameExistsAndIsDistinct) {
  const std::uint16_t target = registers::register_id("alpha");
  std::string other;
  for (unsigned i = 0; i < 1'000'000 && other.empty(); ++i) {
    const std::string candidate = "r" + std::to_string(i);
    if (candidate != "alpha" && registers::register_id(candidate) == target) {
      other = candidate;
    }
  }

  ASSERT_FALSE(other.empty()) << "a 16-bit hash has a collision within a million names";
  EXPECT_EQ(registers::register_id(other), target);
}

// The wire header carries the plane the client used and the ERROR kind a
// replica answers a mismatched request with.
TEST(RegisterId, TheHeaderCarriesTheModeAndAnErrorKind) {
  static_assert(sizeof(registers::RegisterHeader) == 24);
  static_assert(offsetof(registers::RegisterHeader, plane) == 3);
  EXPECT_EQ(static_cast<int>(registers::MsgType::ERROR), 7);
  const registers::RegisterHeader header{};
  EXPECT_EQ(header.plane, 0);
}
