#include "abd_core.h"
#include "commpass.h"
#include "privilege.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <type_traits>
#include <unistd.h>

namespace {
/** Mirrors the fixed-size value of examples/abd_ycsb.cpp (a .cpp, hence the copy). */
template<std::size_t BYTES>
struct Payload {
  std::array<std::uint8_t, BYTES> body;
};

/** A value type with padding: three bytes between `narrow` and `wide`, where `std::uint32_t` aligns to four. */
struct Padded {
  std::uint8_t narrow;
  std::uint32_t wide;
};
}  // namespace

// The cas of the replica compares object representations: all sizeof(T) bytes, as the NIC compares the whole word.
// A T with padding would make two equal values compare unequal, depending on what the padding happened to hold.
// Register<T> static_asserts std::has_unique_object_representations_v<T>. The positive case is pinned here on the
// value types the tree instantiates, the benchmark's payload at its smallest and its largest size. The negative case
// is a compile error by design and cannot be a test: a `registers::Register<Padded>` does not build.
TEST(RegisterCreate, ValueTypesHaveUniqueObjectRepresentations) {
  static_assert(std::has_unique_object_representations_v<std::uint16_t>);
  static_assert(std::has_unique_object_representations_v<std::uint32_t>);
  static_assert(std::has_unique_object_representations_v<std::uint64_t>);
  static_assert(std::has_unique_object_representations_v<abd::Stamped<std::uint16_t>>);
  static_assert(std::has_unique_object_representations_v<abd::Stamped<Payload<2>>>);
  static_assert(std::has_unique_object_representations_v<abd::Stamped<Payload<504>>>);
  static_assert(!std::has_unique_object_representations_v<Padded>, "Padded must be the negative example");

  // Requiring the class as a complete type instantiates its static_asserts, with no engine needed.
  // is_destructible_v needs completeness, and reads as intent.
  static_assert(std::is_destructible_v<commpass::registers::Register<std::uint16_t>>);
  static_assert(std::is_destructible_v<commpass::registers::Register<std::uint64_t>>);
  static_assert(std::is_destructible_v<commpass::registers::Register<abd::Stamped<std::uint16_t>>>);
  static_assert(std::is_destructible_v<commpass::registers::Register<abd::Stamped<Payload<504>>>>);
  SUCCEED() << "every register value type in the tree has unique object representations";
}

// A single-node cluster (empty peer list: no discovery, no backend) is a degenerate but legal deployment of the
// registers. There n = 1 and this node is the only replica, so every primitive is served from its own slot without
// a wire. The test skips where binding a socket to a device needs root.
TEST(RegisterCreate, SingleNodeServesItsOwnSlots) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  auto instance = commpass::Commpass::init("lo");
  auto handle = instance.create_register<std::uint64_t>("epoch");
  ASSERT_EQ(handle.replicas(), 1U);
  const std::size_t own_position = handle.self();

  EXPECT_EQ(handle.read(own_position), 0U);
  handle.write(own_position, 42);
  EXPECT_EQ(handle.read(own_position), 42U);

  // A cas reports what it saw, whether or not it swapped.
  EXPECT_EQ(handle.cas(own_position, 42, 43), 42U);  // compare held: swapped
  EXPECT_EQ(handle.read(own_position), 43U);
  EXPECT_EQ(handle.cas(own_position, 42, 99), 43U);  // compare failed: reports the 43 it found
  EXPECT_EQ(handle.read(own_position), 43U) << "a failed compare must not install `desired`";

  // The deadline overloads take the same inline path and cannot time out.
  EXPECT_TRUE(handle.write(own_position, 44, std::chrono::milliseconds(10)));
  const auto value = handle.read(own_position, std::chrono::milliseconds(10));
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 44U);
  const auto swapped = handle.cas(own_position, 44, 45, std::chrono::milliseconds(10));
  ASSERT_TRUE(swapped.has_value());
  EXPECT_EQ(*swapped, 44U);
  EXPECT_EQ(handle.read(own_position), 45U);

  // Registers are independent slots, not one shared cell.
  auto other = instance.create_register<std::uint64_t>("epoch2");
  EXPECT_EQ(other.read(own_position), 0U);
  EXPECT_EQ(handle.read(own_position), 45U);
}

TEST(RegisterCreate, DuplicateNameThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  auto instance = commpass::Commpass::init("lo");
  (void) instance.create_register<std::uint32_t>("cfg");
  EXPECT_THROW((void) instance.create_register<std::uint32_t>("cfg"), commpass::ConfigError);
}

// The plane is explicit, so a one-sided register is never silently served by messages. Where the plane is
// unavailable, `create_register` throws `ConfigError` (`plane-unsupported`). A single node has no backend at all, so
// the requirement it fails is the backend one.
TEST(RegisterCreate, OneSidedForcedOffRdmaThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");  // single-node: no RDMA
  EXPECT_FALSE(instance.one_sided_supported());
  EXPECT_EQ(instance.one_sided_words_left(), 0U);
  EXPECT_EQ(instance.cluster_size(), 1U);

  try {
    (void) instance.create_register<std::uint64_t>("cw", {.plane = commpass::registers::Plane::ONE_SIDED});
    FAIL() << "a one-sided register without an RDMA backend must not be created";
  } catch (const commpass::ConfigError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::PLANE_UNSUPPORTED)
        << "the code names the missing plane, got: " << error.what();
  }
}

// The shape gate fires before the backend gate. On a host with no RDMA at all, "the backend has no one-sided plane"
// would also be true. So the reason is deterministically the one that will still be wrong on a real cluster.
TEST(RegisterCreate, OneSidedRejectsNonWordValues) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  auto instance = commpass::Commpass::init("lo");
  try {
    (void) instance.create_register<std::uint16_t>("cw2", {.plane = commpass::registers::Plane::ONE_SIDED});
    FAIL() << "a one-sided register is exactly one 8-byte word: creation must throw";
  } catch (const commpass::ConfigError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_CONFIG)
        << "the code names the register's rule, not the plane, got: " << error.what();
  }
}

// The deadline path is tests/unit/runtime/register_deadline_test.cpp: a write and a read returning inside a bounded
// window whether the replica answers or not, on a real two-process cluster on the loopback.
