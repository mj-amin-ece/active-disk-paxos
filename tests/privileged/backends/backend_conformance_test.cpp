// The backend contract on the backends that need a NIC or a namespace: RDMA on the test interface, AF_XDP over a
// veth pair. The UDP half lives in tests/unit/backends/backend_conformance_udp_test.cpp (it needs no root).
#include "afxdp_access.h"
#include "backends/afxdp/backend.h"
#include "backends/backend.h"
#include "commpass.h"
#include "conformance.h"
#include "meta/payload_tag.h"
#include "shell.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/constants.h"
#include "veth_handshake.h"

#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;
using test_support::shell;
using test_support::VethPair;
using test_support::conformance::conformance;
using test_support::conformance::conformance_frames;
using test_support::conformance::conformance_sender;

namespace {
const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

std::string iface_ip(const char *name) {
  return system::NetworkInterface(std::string(name)).default_ip().to_string();
}

}  // namespace

TEST(BackendConformance, Rdma) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }
  if (!system::NetworkInterface(std::string(test_iface())).is_rdma_supported()) {
    GTEST_SKIP() << "no RDMA device on " << test_iface();
  }

  const std::string address = iface_ip(test_iface());
  const Commpass::RemoteNodesList peers{{"r", address + ":13543"}, {"s", address + ":13544"}};
  auto child =
      test_support::spawn([&] { return conformance_sender(test_iface(), peers, 13544, backends::Kind::RDMA, "r"); });
  Commpass receiver =
      Commpass::init(test_iface(), peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = 13543});

  EXPECT_EQ(receiver.backend().idle_policy(), async::Policy::HIGH_THROUGHPUT) << "the RDMA receive spins by default";
  conformance(receiver);
  conformance_frames(receiver);
  test_support::conformance::conformance_capabilities(receiver);

  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

namespace {
// The AF_XDP rig: the far end in its own network namespace sends the conformance bursts over a veth pair; this
// end's instance is the test's.
struct AfxdpSenderRig {
  VethPair veth;
  const Commpass::RemoteNodesList peers{{"r", "10.77.0.1"}, {"s", "10.77.0.2"}};
  test_support::Pipe unshared;
  test_support::Pipe ready;
  test_support::Child child{test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }

    return conformance_sender("cpv1", peers, constants::DEFAULT_PORT, backends::Kind::AFXDP, "r");
  })};
  bool wired{false};

  AfxdpSenderRig() {
    char byte = 0;
    if (!veth.created || read(unshared.read_end, &byte, 1) != 1) {
      return;
    }

    if (shell("ip link set cpv1 netns " + std::to_string(child.pid)) != 0) {
      return;
    }
    if (shell("ip addr add 10.77.0.1/24 dev cpv0 && ip link set cpv0 up") != 0) {
      return;
    }

    wired = write(ready.write_end, "g", 1) == 1;
  }
};
}  // namespace

TEST(BackendConformance, AfxdpOverAVethPairKeepsEveryFrameOfABurst) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  AfxdpSenderRig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }
  ASSERT_TRUE(rig.wired);

  Commpass receiver = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  EXPECT_EQ(receiver.backend().idle_policy(), async::Policy::LOW_POWER);
  conformance(receiver);
  conformance_frames(receiver);

  EXPECT_EQ(test_support::wait_exit(rig.child, 30s), 0) << test_support::drain(rig.child);
}

// On AF_XDP the slot is the UMEM frame. A held frame's address is in no fill-ring entry while it is held: the fill
// ring got a replacement from the pool. The release returns the frame to the pool.
TEST(BackendConformance, AfxdpAHeldFrameLeavesTheFillRingAndReturnsToThePool) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  AfxdpSenderRig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }
  ASSERT_TRUE(rig.wired);

  Commpass receiver = Commpass::init(
      "cpv0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &afxdp = dynamic_cast<backends::afxdp::Backend &>(receiver.backend());

  struct TakeOne : public backends::FrameSink {
    std::optional<net::Held> held;
    std::size_t seen{0};

    void operator()(net::Frame<> &frame) override {
      if (frame.tag() != meta::tag_of<test_support::conformance::Numbered>()) {
        return;
      }
      ++seen;
      if (!held.has_value() && frame.takable()) {
        held.emplace(frame.take());
      }
    }
  } sink;

  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (sink.seen < 8 && std::chrono::steady_clock::now() < give_up) {
    (void) receiver.backend().poll(8, sink);
  }
  ASSERT_TRUE(sink.held.has_value()) << "no takable frame arrived";

  const std::uint64_t address = sink.held->slot();
  for (int i = 0; i < 20; ++i) {
    (void) receiver.backend().poll(8, sink);
    EXPECT_FALSE(test_support::AfxdpAccess::fill_ring_holds(afxdp, address))
        << "the held frame was re-posted to the fill ring";
  }

  const std::uint32_t free_before = test_support::AfxdpAccess::free_frames(afxdp);
  sink.held.reset();  // the release, on the delivering thread
  EXPECT_EQ(test_support::AfxdpAccess::free_frames(afxdp), free_before + 1)
      << "the released frame did not return to the pool";
  EXPECT_EQ(receiver.backend().held_slots(), 0U);

  const auto drain = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < drain
         && sink.seen < test_support::conformance::BURST + (2 * test_support::conformance::FRAMES_BURST)) {
    (void) receiver.backend().poll(8, sink);
  }

  EXPECT_EQ(test_support::wait_exit(rig.child, 30s), 0) << test_support::drain(rig.child);
}

// The far end sends twice what this end's fill ring holds while this end sleeps, so the kernel drains the ring
// and drops. Then it sends a trickle, and every frame of the trickle must arrive: the refill after the first
// poll woke the kernel. On a veth pair in copy mode the kernel may poll the ring without a wake-up. So the flag
// test in afxdp_wakeup_test.cpp is the one that fails without the wake-up, and this one pins the behaviour under
// pressure.
TEST(BackendConformance, AfxdpOverAVethPairResumesAfterAnEmptyFillRing) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  VethPair veth;
  if (!veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  const Commpass::RemoteNodesList peers{{"r", "10.77.0.1"}, {"s", "10.77.0.2"}};
  static constexpr std::uint64_t BURST_BIG = 4096;  // twice the half of the default UMEM the fill ring holds
  static constexpr std::uint64_t TRICKLE = 100;

  test_support::Pipe unshared;
  test_support::Pipe ready;
  auto child = test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }

    return test_support::conformance::burst_then_trickle_sender("cpv1", peers, constants::DEFAULT_PORT,
                                                                backends::Kind::AFXDP, "r", BURST_BIG, TRICKLE, 700ms);
  });

  char byte = 0;
  ASSERT_EQ(read(unshared.read_end, &byte, 1), 1);
  ASSERT_EQ(shell("ip link set cpv1 netns " + std::to_string(child.pid)), 0);
  ASSERT_EQ(shell("ip addr add 10.77.0.1/24 dev cpv0 && ip link set cpv0 up"), 0);
  ASSERT_EQ(write(ready.write_end, "g", 1), 1);

  Commpass receiver = Commpass::init(
      "cpv0", peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  std::this_thread::sleep_for(800ms);  // the burst lands while this end does not poll: the fill ring drains; the
                                       // trickle comes 700 ms after it, while this end polls

  test_support::conformance::Collect sink;
  const auto give_up = std::chrono::steady_clock::now() + 3s;
  std::size_t trickle_seen = 0;
  while (trickle_seen < TRICKLE && std::chrono::steady_clock::now() < give_up) {
    (void) receiver.backend().poll(8, sink);
    trickle_seen = 0;
    for (const auto number : sink.seen) {
      trickle_seen += number >= BURST_BIG ? 1 : 0;
    }
  }

  EXPECT_EQ(trickle_seen, TRICKLE) << "the trickle after the drained ring: " << trickle_seen << " of " << TRICKLE
                                   << " frames arrived";
  EXPECT_EQ(test_support::wait_exit(child, 30s), 0) << test_support::drain(child);
}
