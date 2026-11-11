// The state as plain memory: a state created through create_state<T> is page-aligned memory owned by the instance,
// with no BPF map and no CAP_BPF behind it. The first kernel-side routine that names its type offloads it (the
// privileged state_offload_test). One state per type, several types; the handle outlives the instance.
#include "commpass.h"
#include "state_access.h"
#include "utils/error.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <typeindex>
#include <unistd.h>

using namespace commpass;

namespace {

struct Counter : commpass::State {
  std::uint64_t hits{0};
  std::uint32_t last{0};
};

struct Flag : commpass::State {
  std::uint8_t set{0};
};

}  // namespace

TEST(State, ACreatedStateIsPlainMemory) {
  auto instance = Commpass::init("lo");
  const auto counter = instance.create_state<Counter>();
  counter->hits = 7;

  EXPECT_EQ(test_support::StateAccess::map_fd(instance, typeid(Counter)), -1)
      << "a state is plain memory until a kernel-side routine reads it";
  EXPECT_FALSE(test_support::StateAccess::is_offloaded(instance, typeid(Counter)));

  const auto page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
  EXPECT_GE(test_support::StateAccess::mapped_size(instance, typeid(Counter)), sizeof(Counter));
  EXPECT_EQ(test_support::StateAccess::mapped_size(instance, typeid(Counter)) % page, 0U)
      << "the mapping is page-rounded (the map's mmap needs whole pages)";
  EXPECT_EQ(counter->hits, 7U);
}

TEST(State, StatesOfTwoTypesCoexistAndASecondOfOneTypeIsRefusedByCode) {
  auto instance = Commpass::init("lo");
  const auto counter = instance.create_state<Counter>();
  const auto flag = instance.create_state<Flag>();
  flag->set = 1;
  counter->last = 3;

  EXPECT_EQ(flag->set, 1U);
  EXPECT_EQ(counter->last, 3U);
  EXPECT_EQ(test_support::StateAccess::map_fd(instance, typeid(Flag)), -1);

  try {
    (void) instance.create_state<Counter>();
    FAIL() << "a second state of one type";
  } catch (const LogicError &e) {
    EXPECT_EQ(e.code(), ErrorCode::BAD_ARGUMENT);
  }
}

TEST(State, TheHandleOutlivesTheInstance) {
  std::shared_ptr<Counter> counter;
  {
    auto instance = Commpass::init("lo");
    counter = instance.create_state<Counter>();
    counter->hits = 42;
  }
  EXPECT_EQ(counter->hits, 42U);  // the memory lives while a handle does (asan would catch a use after unmap)
}
