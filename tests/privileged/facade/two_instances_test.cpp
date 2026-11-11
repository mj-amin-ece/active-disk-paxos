// Two instances in one process on one interface. The interface takes one XDP program (the kernel's rule), so two
// instances that both need the hook share one dispatcher. They share it through a process-wide table keyed by
// ifindex, and the last owner detaches it.
#include "commpass.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "xdp_access.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <unistd.h>

using namespace commpass;

namespace {
struct Probe {
  std::uint32_t value;
};
}  // namespace

TEST(TwoInstances, ShareOneDispatcherOnOneInterface) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13610"}, {"b", "127.0.0.1:13611"}};
  std::optional<Commpass> node_b;
  std::thread second([&] {
    node_b.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13611}));
  });
  auto node_a = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13610});
  second.join();
  ASSERT_TRUE(node_b.has_value());

  EXPECT_EQ(&node_a.xdp_dispatcher(), &node_b->xdp_dispatcher()) << "one dispatcher per interface per process";
  node_a.ack_kernel<Probe>(meta::Condition::none(), meta::Updates({}));
  node_b->ack_kernel<Probe>(meta::Condition::none(), meta::Updates({}));
  const int link = test_support::XdpAccess::link_fd(node_a.xdp_dispatcher());
  EXPECT_GE(link, 0);

  node_b.reset();  // the last owner detaches, not the first to go
  EXPECT_EQ(test_support::XdpAccess::link_fd(node_a.xdp_dispatcher()), link)
      << "the program is still attached: a is alive";
}

TEST(TwoInstances, ASecondInstanceAfterTheFirstIsGoneAttachesAgain) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the dispatcher attaches to lo, which requires root";
  }

  {
    auto node_a = Commpass::init("lo", {}, Commpass::Options{.port = 13612});
    (void) node_a.xdp_dispatcher();
  }

  auto node_c = Commpass::init("lo", {}, Commpass::Options{.port = 13613});
  EXPECT_GE(test_support::XdpAccess::link_fd(node_c.xdp_dispatcher()), 0)
      << "the table forgot the detached dispatcher and attached a fresh one";
}

// The shared dispatcher is mutated from two threads when two instances register kernel-side routines at once:
// the slot bitmap, the subprogram vector, the freplace attach. Its last owner's teardown can overlap a new owner's
// attach. Both must be safe: the registrations serialised inside the dispatcher, the teardown handed over to the
// next owner under the table's lock. Run under the tsan preset too.
TEST(TwoInstances, RegisterKernelRoutinesFromTwoThreadsAtOnce) {
  const char *iface = std::getenv("COMMPASS_TEST_IFACE");
  if (geteuid() != 0 || iface == nullptr || if_nametoindex(iface) == 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const std::string address = system::NetworkInterface(std::string(iface)).default_ip().to_string();
  const Commpass::RemoteNodesList peers{{"a", address + ":13660"}, {"b", address + ":13661"}};
  std::optional<Commpass> node_b;
  std::thread second([&] {
    node_b.emplace(Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13661}));
  });
  auto node_a = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13660});
  second.join();
  ASSERT_TRUE(node_b.has_value());

  struct Hit : commpass::State {
    std::uint64_t hits{0};
  };

  const auto state_a = node_a.create_state<Hit>();
  const auto state_b = node_b->create_state<Hit>();

  // Each instance registers its kernel-side routine on its own thread, at once.
  std::thread thread_a([&] {
    node_a.ack_kernel<Probe>(meta::Condition("{} == 1", &Probe::value), {U("{} = {} + 1", &Hit::hits, &Hit::hits)});
  });
  std::thread thread_b([&] {
    node_b->receive_kernel<Probe>(meta::Condition("{} == 2", &Probe::value),
                                  {U("{} = {} + 1", &Hit::hits, &Hit::hits)});
  });
  thread_a.join();
  thread_b.join();
  EXPECT_EQ(&node_a.xdp_dispatcher(), &node_b->xdp_dispatcher()) << "two dispatchers on one interface";

  // The teardown overlap: the last owner goes while a new owner attaches.
  for (int round = 0; round < 3; ++round) {
    std::optional<Commpass> node_c;
    std::thread thread_c([&] {
      node_c.emplace(Commpass::init(iface, {}, Commpass::Options{.port = static_cast<std::uint16_t>(13670 + round)}));
      const auto state_c = node_c->create_state<Hit>();
      node_c->receive_kernel<Probe>(
          meta::Condition("{} == 3", &Probe::value),
          {U("{} = {} + 1", &Hit::hits, &Hit::hits)});  // attaches: shares or re-creates the dispatcher
    });

    if (round == 0) {
      node_b.reset();      // an owner goes while c attaches
      node_a.~Commpass();  // the last of the first two: its destructor is the teardown that may overlap c's attach
      new (&node_a) Commpass(Commpass::init(
          iface, {}, Commpass::Options{.port = 13680}));  // a fresh single instance, so the test's own cleanup is sane
    }

    thread_c.join();
    ASSERT_TRUE(node_c.has_value());
  }
}
