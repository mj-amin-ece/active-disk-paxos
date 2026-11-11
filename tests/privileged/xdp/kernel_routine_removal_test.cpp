// A kernel-side routine reaches the backend through `backends::Offload` and comes back as a handle that names it.
// `remove()` detaches the program and frees its dispatcher slot for the next registration. A removed quorum's handle
// then throws `LogicError` (`stale-quorum-handle`). Needs root (XDP on the loopback).
#include "backends/offload.h"
#include "commpass.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "utils/error.h"
#include "xdp/quorum_handle.h"
#include "xdp_access.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;
using U = meta::Update;

namespace {
struct Probe {
  std::int32_t first_field;
  std::int32_t second_field;
};

struct Vote {
  std::uint32_t value;
};

struct Counter : commpass::State {
  std::uint64_t hits{0};
};
}  // namespace

// A handle that names no routine says so, and a second `remove()` throws `LogicError`.
TEST(KernelRoutineRemoval, ARemovedRoutinesSlotIsTakenByTheNext) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  auto instance = Commpass::init("lo");
  [[maybe_unused]] const auto counter = instance.create_state<Counter>();
  const backends::OffloadHandle none;
  EXPECT_FALSE(none.names_routine());

  backends::OffloadHandle first =
      instance.receive_kernel<Probe>(meta::Condition("{} == 1", &Probe::first_field),
                                     meta::Updates({U("{} = {} + 1", &Counter::hits, &Counter::hits)}));
  ASSERT_TRUE(first.names_routine());
  EXPECT_EQ(test_support::XdpAccess::used_slots(instance.xdp_dispatcher()), 1U);

  const std::size_t slot = first.slot();
  first.remove();
  EXPECT_FALSE(first.names_routine()) << "a removed routine's handle names nothing";
  EXPECT_EQ(test_support::XdpAccess::used_slots(instance.xdp_dispatcher()), 0U);
  EXPECT_THROW(first.remove(), LogicError) << "removed twice";

  const backends::OffloadHandle second =
      instance.receive_kernel<Probe>(meta::Condition("{} == 2", &Probe::first_field),
                                     meta::Updates({U("{} = {} + 1", &Counter::hits, &Counter::hits)}));
  ASSERT_TRUE(second.names_routine());
  EXPECT_EQ(second.slot(), slot) << "the freed slot is the next registration's";
  EXPECT_EQ(test_support::XdpAccess::used_slots(instance.xdp_dispatcher()), 1U);
}

TEST(KernelRoutineRemoval, ARemovedQuorumHandleAnswersStale) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13670"}, {"b", "127.0.0.1:13671"}, {"c", "127.0.0.1:13672"}};
  std::optional<Commpass> node_b;
  std::optional<Commpass> node_c;
  std::thread second([&] {
    node_b.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13671}));
  });
  std::thread third([&] {
    node_c.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13672}));
  });
  Commpass node_a = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13670});
  second.join();
  third.join();
  ASSERT_TRUE(node_b.has_value() && node_c.has_value());

  xdp::QuorumHandle quorum = node_a.quorum_kernel<Vote>(2, meta::Condition("{} == 1", &Vote::value), meta::Updates({}));
  ASSERT_TRUE(quorum.valid());
  EXPECT_EQ(quorum.tally(), 0U);

  quorum.remove();
  EXPECT_FALSE(quorum.valid()) << "a removed quorum's handle names nothing";
  try {
    (void) quorum.tally();
    FAIL() << "a removed quorum answers stale";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::STALE_QUORUM_HANDLE);
  }
  EXPECT_THROW(quorum.reset(), LogicError);
  EXPECT_THROW(quorum.remove(), LogicError) << "removed twice";
  EXPECT_EQ(test_support::XdpAccess::used_slots(node_a.xdp_dispatcher()), 0U);

  // A hand-built handle naming a slot the dispatcher does not have is invalid. It is not a throw out of a
  // noexcept query, which would end the program.
  const xdp::QuorumHandle wild(node_a.xdp_dispatcher(), 999, 0);
  EXPECT_FALSE(wild.valid());
  EXPECT_THROW((void) wild.tally(), LogicError);
}

// The kernel-side ack of `ack_kernel_udp_test`, in one process: the echo arrives while the routine is installed and
// stops once it is removed.
TEST(KernelRoutineRemoval, ARemovedRoutineNoLongerRuns) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13673"}, {"s", "127.0.0.1:13674"}};
  std::optional<Commpass> receiver;
  std::thread second([&] {
    receiver.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13673}));
  });
  Commpass sender = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13674});
  second.join();
  ASSERT_TRUE(receiver.has_value());

  backends::OffloadHandle ack =
      receiver->ack_kernel<Probe>(meta::Condition("{} == 3", &Probe::first_field), {U("{} = 2", &Probe::first_field)});
  ASSERT_TRUE(ack.names_routine());

  const net::Position r_position = sender.cluster().position("r");
  int echoes = 0;
  sender.receive<Probe>(std::true_type{}, [&](net::Position, Probe &) { ++echoes; });
  const auto give_up = std::chrono::steady_clock::now() + 15s;
  while (echoes == 0 && std::chrono::steady_clock::now() < give_up) {
    Probe probe{3, 10};
    (void) sender.backend().send(r_position, probe);
    (void) sender.step(300ms);
  }
  ASSERT_GT(echoes, 0) << "the kernel echo never reached the sender";

  ack.remove();
  EXPECT_EQ(test_support::XdpAccess::used_slots(receiver->xdp_dispatcher()), 0U);
  const int before = echoes;
  for (int i = 0; i < 5; ++i) {
    Probe probe{3, 10};
    (void) sender.backend().send(r_position, probe);
    (void) sender.step(100ms);
  }
  EXPECT_EQ(echoes, before) << "a removed routine echoed";
}
