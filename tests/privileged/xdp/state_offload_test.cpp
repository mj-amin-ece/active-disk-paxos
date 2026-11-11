// The offload: the first kernel-side routine that names a state's type creates the state's BPF map. It moves the
// bytes into the map, under the same address the handle holds. From then on the handle writes the map the kernel
// reads.
#include "commpass.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "state_access.h"

#include <array>
#include <bpf/bpf.h>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <typeindex>
#include <unistd.h>

using namespace commpass;

namespace {
struct Probe {
  std::uint32_t value;
};

struct Counter : commpass::State {
  std::uint64_t hits{0};
  std::uint32_t last{0};
};
}  // namespace

TEST(State, AKernelRoutineOffloadsTheStateItReadsAndKeepsTheHandleValid) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a kernel-side routine attaches to lo, which requires root";
  }

  auto instance = Commpass::init("lo");
  const auto counter = instance.create_state<Counter>();
  Counter *before = counter.get();
  counter->hits = 7;
  counter->last = 9;
  ASSERT_FALSE(test_support::StateAccess::is_offloaded(instance, typeid(Counter)));

  instance.receive_kernel<Probe>(meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates({meta::Update("{} = {} + 1", &Counter::hits, &Counter::hits)}));
  EXPECT_EQ(counter.get(), before) << "the offload moved the state";
  EXPECT_TRUE(test_support::StateAccess::is_offloaded(instance, typeid(Counter)));
  const int fd = test_support::StateAccess::map_fd(instance, typeid(Counter));
  ASSERT_GE(fd, 0);

  // The kernel's view of the state: the map's one entry.
  std::array<std::uint8_t, sizeof(Counter)> bytes{};
  const int key = 0;
  ASSERT_EQ(bpf_map_lookup_elem(fd, &key, bytes.data()), 0) << strerror(errno);
  Counter kernel_view{};
  std::memcpy(&kernel_view, bytes.data(), sizeof(Counter));
  EXPECT_EQ(kernel_view.hits, 7U) << "the bytes written before the offload are what the kernel reads";
  EXPECT_EQ(kernel_view.last, 9U);

  // A write through the handle after the offload lands in the map.
  counter->hits = 8;
  ASSERT_EQ(bpf_map_lookup_elem(fd, &key, bytes.data()), 0) << strerror(errno);
  std::memcpy(&kernel_view, bytes.data(), sizeof(Counter));
  EXPECT_EQ(kernel_view.hits, 8U) << "the handle writes the map after the offload";
}

TEST(State, ASecondRoutineOnTheSameStateReusesTheMap) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a kernel-side routine attaches to lo, which requires root";
  }

  auto instance = Commpass::init("lo");
  const auto counter = instance.create_state<Counter>();

  instance.receive_kernel<Probe>(meta::Condition("{} == 1", &Probe::value),
                                 meta::Updates({meta::Update("{} = 1", &Counter::last)}));
  const int fd = test_support::StateAccess::map_fd(instance, typeid(Counter));

  instance.receive_kernel<Probe>(meta::Condition("{} == 2", &Probe::value),
                                 meta::Updates({meta::Update("{} = 2", &Counter::last)}));
  EXPECT_EQ(test_support::StateAccess::map_fd(instance, typeid(Counter)), fd)
      << "one map per state, shared by its routines";
}

TEST(State, ARoutineNamingAStateNeverCreatedIsRefusedByCode) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a kernel-side routine attaches to lo, which requires root";
  }

  auto instance = Commpass::init("lo");
  try {
    instance.receive_kernel<Probe>(meta::Condition("{} == 1", &Probe::value),
                                   meta::Updates({meta::Update("{} = 1", &Counter::last)}));
    FAIL() << "a routine over a state that does not exist";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
  }
}
