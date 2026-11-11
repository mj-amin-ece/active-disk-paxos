// The io_uring example backend: a backend built outside the library from the installed headers alone and registered
// by the program. It goes through the same conformance suite as the shipped ones. In a tree built without liburing
// the conformance test keeps its name and skips.
#include "backends/backend.h"
#include "backends/registry.h"
#include "commpass.h"
#include "conformance.h"
#include "mem/arena_geometry.h"
#include "peers.h"
#include "privilege.h"
#include "system/cluster.h"
#include "two_process.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#if COMMPASS_IO_URING
#include "io_uring/backend.h"
#include "io_uring/register.h"
#endif

using namespace commpass;
using namespace std::chrono_literals;

#if COMMPASS_IO_URING
// Declared inside the condition: a tree built without liburing uses none of them.
using test_support::conformance::conformance;
using test_support::conformance::conformance_capabilities;
using test_support::conformance::conformance_frames;
using test_support::conformance::conformance_sender;

// The kind is a constant of the header, so a registration before main needs
// no static-initialisation order.
static_assert(examples::uring::Backend::KIND == backends::Kind("IO_URING"));

namespace {
// Registered before main, so it precedes every init of this binary (the
// table is sealed by the first one).
const bool REGISTERED = [] {
  examples::uring::register_io_uring(backends::Registry::builtin());
  return true;
}();
}  // namespace

TEST(IoUring, RegistersUnderItsName) {
  backends::Registry table;
  backends::register_builtin_backends(table);
  examples::uring::register_io_uring(table);

  ASSERT_EQ(table.find("IO_URING"), examples::uring::Backend::KIND);
  const backends::Entry &entry = table.entry(examples::uring::Backend::KIND);
  EXPECT_EQ(entry.name, "IO_URING");
  EXPECT_FALSE(entry.one_process_per_host);
  EXPECT_EQ(entry.capabilities, nullptr) << "no blob: the port is the record's";
  EXPECT_EQ(table.entries().back().name, "IO_URING") << "after the shipped three: AUTO never picks it";
  EXPECT_TRUE(REGISTERED);
}

// A ring the kernel cannot set up makes the probe return false, never crash. The probe is the entry's `supported`
// on the local node.
TEST(IoUring, AProbeThatCannotSetUpARingSaysUnsupported) {
  EXPECT_FALSE(examples::uring::Backend::probe(0)) << "zero entries: EINVAL";
  EXPECT_EQ(examples::uring::Backend::probe(examples::uring::Backend::RING_ENTRIES),
            examples::uring::Backend::kernel_has_io_uring());
}

// A broadcast is one send per peer over one SEND slot. When no send operation is free, every one of them is refused.
// The slot goes back to the pool once, and the broadcast returns false: a refusal, as a full socket buffer is for
// `sendto`. Nothing reaps a completion here, since the backend is never polled, so the operations fill up.
TEST(IoUring, ABroadcastRefusedForEveryPeerReturnsFalse) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  if (!examples::uring::Backend::kernel_has_io_uring()) {
    GTEST_SKIP() << "this kernel refuses io_uring";
  }

  // Two peers at their own ports on the loopback, which nobody listens on: the broadcast is a loop of two sends.
  system::Cluster cluster(std::string("lo"));
  cluster.local().set_port(13690);
  const test_support::PeerSpec first{.name = "peer-0", .ip = "127.0.0.1", .port = 13691};
  const test_support::PeerSpec second{.name = "peer-1", .ip = "127.0.0.1", .port = 13692};
  test_support::assign_positions(cluster, {first, second});
  cluster.add_remote(test_support::make_remote(first));
  cluster.add_remote(test_support::make_remote(second));
  examples::uring::Backend backend(cluster, cluster.local().interface(), 0, mem::ArenaGeometry{});

  // Every send operation is taken, two a broadcast.
  for (std::size_t broadcast = 0; broadcast < examples::uring::Backend::SEND_OPS / 2; ++broadcast) {
    auto packet = backend.create_packet(sizeof(std::uint64_t));
    ASSERT_TRUE(backend.transmit_broadcast(packet)) << "broadcast " << broadcast;
  }

  auto refused = backend.create_packet(sizeof(std::uint64_t));
  bool sent = true;
  EXPECT_NO_THROW(sent = backend.transmit_broadcast(refused)) << "the slot was released once per refused peer";
  EXPECT_FALSE(sent);
  EXPECT_EQ(backend.stats().send_drops, 2U) << "one drop per peer";

  // The slot went back to the pool: the next packet can take it.
  EXPECT_NO_THROW((void) backend.create_packet(sizeof(std::uint64_t)));
}

TEST(BackendConformance, IoUring) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  if (!examples::uring::Backend::kernel_has_io_uring()) {
    GTEST_SKIP() << "this kernel refuses io_uring";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13680"}, {"s", "127.0.0.1:13681"}};
  auto child =
      test_support::spawn([&] { return conformance_sender("lo", peers, 13681, examples::uring::Backend::KIND, "r"); });
  Commpass receiver =
      Commpass::init("lo", peers,
                     Commpass::Options{.backend = examples::uring::Backend::KIND,
                                       .port = 13680,
                                       .bootstrap_timeout = test_support::conformance::BOOTSTRAP_BOUND});

  EXPECT_EQ(receiver.backend_kind(), examples::uring::Backend::KIND);
  EXPECT_EQ(backends::to_string(receiver.backend_kind()), "IO_URING");

  // A send's own completion wakes the loop without a frame. A step bounded by
  // a timeout must wait through such wakes to its deadline, not end on the
  // first of them. Here four sends are posted, whose completions are the only
  // thing the descriptor reports.
  {
    const net::Position peer = receiver.cluster().position("s");
    for (std::uint64_t number = 0; number < 4; ++number) {
      test_support::conformance::Numbered quiet{1000 + number};
      (void) receiver.backend().send(peer, quiet);
    }
    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(receiver.step(150ms)) << "a send's completion is not an event";
    EXPECT_GE(std::chrono::steady_clock::now() - start, 120ms) << "the step ended on a wake that delivered nothing";
  }

  conformance(receiver);
  conformance_frames(receiver);
  conformance_capabilities(receiver);
  EXPECT_EQ(receiver.backend().multicast(), nullptr) << "the loop: no group";
  EXPECT_EQ(receiver.backend().offload(), nullptr) << "no kernel-side seam";

  // A backend without an offload answers the kernel-side question from that
  // fact alone. The privileged XDP probe (an attach and detach on the
  // interface) is never run for an answer that is false regardless. As root
  // the probe would otherwise run here.
  EXPECT_FALSE(receiver.is_kernel_action_supported());
  EXPECT_FALSE(receiver.local_system().interface().xdp_probed()) << "the probe ran for a backend that cannot offload";

  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}
#else
// The tree was built without liburing. The preprocessor keeps this definition in place of the one above, so the
// test keeps its name and reports a skip.
TEST(BackendConformance, IoUring) {
  GTEST_SKIP() << "built without liburing (COMMPASS_IO_URING off): the io_uring example backend is not in this tree";
}
#endif
