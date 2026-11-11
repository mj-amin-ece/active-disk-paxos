#include "runtime/registers/message.h"

#include <cstddef>
#include <gtest/gtest.h>
#include <type_traits>

using commpass::registers::MsgType;
using commpass::registers::RegisterHeader;

TEST(RegisterMessage, HeaderLayoutIsPinned) {
  static_assert(sizeof(RegisterHeader) == 24);
  static_assert(std::is_trivially_copyable_v<RegisterHeader>);

  static_assert(offsetof(RegisterHeader, version) == 0);
  static_assert(offsetof(RegisterHeader, reserved) == 1);
  static_assert(offsetof(RegisterHeader, type) == 2);
  static_assert(offsetof(RegisterHeader, reg_id) == 4);
  static_assert(offsetof(RegisterHeader, value_bytes) == 6);
  static_assert(offsetof(RegisterHeader, op_id) == 8);
  static_assert(offsetof(RegisterHeader, detail) == 16);

  SUCCEED();
}

// The kinds are the wire contract of the primitive plane: three request/reply
// pairs, and the numbering is what a peer running another build decodes.
TEST(RegisterMessage, KindsArePinned) {
  EXPECT_EQ(static_cast<int>(MsgType::READ), 1);
  EXPECT_EQ(static_cast<int>(MsgType::READ_REPLY), 2);
  EXPECT_EQ(static_cast<int>(MsgType::WRITE), 3);
  EXPECT_EQ(static_cast<int>(MsgType::WRITE_ACK), 4);
  EXPECT_EQ(static_cast<int>(MsgType::CAS), 5);
  EXPECT_EQ(static_cast<int>(MsgType::CAS_REPLY), 6);
  EXPECT_EQ(static_cast<int>(MsgType::ERROR), 7);

  // The liveness probe and its answer follow the refusal.
  EXPECT_EQ(static_cast<int>(MsgType::PROBE), 8);
  EXPECT_EQ(static_cast<int>(MsgType::PROBE_ACK), 9);
}

// The frame tag of a register message is a wire value of the library, pinned by a specialisation. A payload's tag
// is otherwise the hash of its type's name, and a rename of the header must not move what the wire carries.
TEST(RegisterMessage, TheFrameTagIsPinned) {
  EXPECT_EQ(commpass::meta::tag_of<RegisterHeader>(), commpass::registers::REGISTER_FRAME_TAG);
  EXPECT_EQ(commpass::registers::REGISTER_FRAME_TAG, 0x0058);
  EXPECT_NE(commpass::meta::tag_of<RegisterHeader>(),
            commpass::meta::fnv16(commpass::meta::type_name<RegisterHeader>()))
      << "the pin is what decides the tag, not the type's name";
}

// The frame header's tag names the type. The header's own first bytes are a version and a reserved byte, not magic.
TEST(RegisterMessage, DefaultsCarryTheVersion) {
  const RegisterHeader header{};
  EXPECT_EQ(header.version, 1);
  EXPECT_EQ(header.reserved, 0);
  EXPECT_EQ(header.type, MsgType::READ);
  EXPECT_EQ(header.value_bytes, 0);
  EXPECT_EQ(header.detail, 0U);
}
