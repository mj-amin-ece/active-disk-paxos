#include "afxdp_access.h"
#include "backends/afxdp/backend.h"
#include "backends/backend.h"
#include "commpass.h"
#include "privilege.h"
#include "shell.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/constants.h"
#include "veth_handshake.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;
using test_support::VethPair;

// The data-path harness: two processes with one Commpass each send one frame through a backend's real path and
// check every byte of the echo. UDP runs on loopback, RDMA over the test interface's device, which may be a
// Soft-RoCE one. AF_XDP runs over a veth pair whose far end lives in the child's network namespace: two AF_XDP
// instances share an interface only with flow steering, which a veth lacks.
namespace {
// 64 words derived from a counter: a mismatch names the word.
struct Pattern {
  std::array<std::uint64_t, 64> words;

  static Pattern of(std::uint64_t counter) {
    Pattern pattern{};
    for (std::size_t i = 0; i < pattern.words.size(); ++i) {
      // The counter and the index each multiplied by an odd 64-bit constant, then XORed: every word differs.
      pattern.words[i] = ((counter + 1) * 0x9E3779B97F4A7C15ULL) ^ (i * 0xD1B54A32D192ED03ULL);
    }
    return pattern;
  }
};

const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

std::string iface_ip(const char *name) {
  return system::NetworkInterface(std::string(name)).default_ip().to_string();
}

// The responder echoes the first frame back to its sender and stops. It exits 0 when that frame carried the
// expected pattern, 4 otherwise.
int responder(const char *iface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
              std::optional<backends::Kind> method) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = method, .port = port});

  bool matched = false;
  node_b.receive<Pattern>([](net::Position, const Pattern &) { return true; },
                          [&](net::Position from, Pattern &pattern) {
                            matched = (pattern.words == Pattern::of(7).words);
                            node_b.backend().send(from, pattern);
                            node_b.stop();
                          });

  node_b.run();
  return matched ? 0 : 4;
}

// The initiator: sends the pattern, steps the loop until the echo, checks every word. Over AF_XDP it goes on to
// the transmit path's refusals: a foreign packet, a full ring, a refused wake-up.
void round_trip(const char *iface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
                std::optional<backends::Kind> method, const std::string &peer) {
  Commpass node_a = Commpass::init(iface, peers, Commpass::Options{.backend = method, .port = port});
  Pattern pattern = Pattern::of(7);
  std::optional<Pattern> echo;
  node_a.receive<Pattern>(std::true_type{}, [&](net::Position, Pattern &message) { echo = message; });

  std::this_thread::sleep_for(300ms);  // the responder registers its action after its init returns
  node_a.backend().send(node_a.cluster().position(peer), pattern);
  const auto give_up = std::chrono::steady_clock::now() + 3000ms;
  while (!echo.has_value() && std::chrono::steady_clock::now() < give_up) {
    (void) node_a.step(3000ms);
  }

  ASSERT_TRUE(echo.has_value()) << "no echo within 3 s";
  for (std::size_t i = 0; i < pattern.words.size(); ++i) {
    EXPECT_EQ(echo->words[i], pattern.words[i]) << "word " << i;
  }

  if (method == backends::Kind::AFXDP) {
    // A send of a packet this backend did not create throws `LogicError` (`foreign-buffer`): AF_XDP does not
    // copy a foreign buffer into a fresh frame.
    std::array<std::uint8_t, 128> elsewhere{};
    net::Packet<mem::ViewBuffer> foreign(mem::ViewBuffer(elsewhere.data(), elsewhere.size()),
                                         node_a.backend().create_packet(0).header_bytes());
    try {
      (void) node_a.backend().send(node_a.cluster().position(peer), foreign);
      ADD_FAILURE() << "a foreign packet was sent over AF_XDP";
    } catch (const LogicError &error) {
      EXPECT_EQ(error.code(), ErrorCode::FOREIGN_BUFFER);
    }

    // The transmit ring full after one completion pass: the send returns false, the drop is counted, the frame
    // goes back to the pool. Nothing leaks, nothing throws.
    auto &afxdp = dynamic_cast<backends::afxdp::Backend &>(node_a.backend());
    const std::uint32_t frames = test_support::AfxdpAccess::free_frames(afxdp);
    ASSERT_GT(test_support::AfxdpAccess::fill_tx_ring(afxdp), 0U);
    const std::uint64_t drops = node_a.backend().stats().send_drops;
    EXPECT_FALSE(node_a.backend().send(node_a.cluster().position(peer), pattern))
        << "a full transmit ring is a refusal";
    EXPECT_EQ(node_a.backend().stats().send_drops, drops + 1);
    EXPECT_EQ(test_support::AfxdpAccess::free_frames(afxdp), frames) << "the refused frame did not go back to the pool";

    // A refused TX wake-up is retried before the loop blocks and at the next poll. Without the retry the frames
    // stay in the ring after a refused kick: nothing asks again before the next send, which waits for their echo.
    test_support::AfxdpAccess::mark_tx_kick_refused(afxdp);
    EXPECT_FALSE(node_a.backend().arm_readiness()) << "the retry succeeded on an idle veth: nothing to poll again for";
    EXPECT_FALSE(test_support::AfxdpAccess::tx_kick_pending(afxdp))
        << "arm_readiness did not retry the refused wake-up";
    test_support::AfxdpAccess::mark_tx_kick_refused(afxdp);

    struct Nothing : public backends::FrameSink {
      void operator()(net::Frame<> & /*frame*/) override {}
    } nothing;

    (void) node_a.backend().poll(8, nothing);
    EXPECT_FALSE(test_support::AfxdpAccess::tx_kick_pending(afxdp)) << "poll did not retry the refused wake-up";

    // The retry is rate-limited: a refused kick is not re-issued before its retry time, but the loop still polls
    // again instead of blocking. Once due, it is retried and clears.
    test_support::AfxdpAccess::mark_tx_kick_refused(afxdp);
    test_support::AfxdpAccess::set_tx_kick_retry_in(afxdp, std::chrono::seconds(5));
    EXPECT_TRUE(node_a.backend().arm_readiness()) << "a pending kick before its retry time must keep the loop polling";
    EXPECT_TRUE(test_support::AfxdpAccess::tx_kick_pending(afxdp)) << "the kick was retried before its time";
    test_support::AfxdpAccess::set_tx_kick_retry_in(afxdp, std::chrono::seconds(0));
    EXPECT_FALSE(node_a.backend().arm_readiness());
    EXPECT_FALSE(test_support::AfxdpAccess::tx_kick_pending(afxdp));
  }
}

// A responder that checks the frame's length before echoing. The bytes after the headers must be exactly the
// pattern's, not the UDP receive's whole 1500-byte slot. It inspects the raw frame, so it polls the backend with
// its own sink instead of a typed routine. Exits 0 on an exact echo, 4 on a wrong length, 3 without a frame.
int exact_length_responder(const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port});

  struct ExactEcho : public backends::FrameSink {
    Commpass &node_b;
    bool got{false};
    bool exact{false};

    explicit ExactEcho(Commpass &instance) : node_b(instance) {}

    void operator()(net::Frame<> &frame) override {
      got = true;
      exact = (frame.packet().size() - frame.packet().header_bytes() == sizeof(Pattern));
      node_b.backend().send(frame.sender(), frame.packet());
    }
  } sink(node_b);

  const auto give_up = std::chrono::steady_clock::now() + 5000ms;
  while (!sink.got && std::chrono::steady_clock::now() < give_up) {
    if (node_b.backend().poll(8, sink) == 0) {
      std::this_thread::sleep_for(1ms);
    }
  }
  if (!sink.got) {
    return 3;
  }
  return sink.exact ? 0 : 4;
}
}  // namespace

TEST(DataPath, UdpDeliversExactlyTheLength) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13487"}, {"b", "127.0.0.1:13488"}};
  auto child = test_support::spawn([&] { return exact_length_responder(peers, 13488); });
  round_trip("lo", peers, 13487, backends::Kind::UDP, "b");
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

TEST(DataPath, UdpRoundTripCarriesTheBytes) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13481"}, {"b", "127.0.0.1:13482"}};
  auto child = test_support::spawn([&] { return responder("lo", peers, 13482, backends::Kind::UDP); });
  round_trip("lo", peers, 13481, backends::Kind::UDP, "b");
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

TEST(DataPath, RdmaRoundTripCarriesTheBytes) {
  if (geteuid() != 0 || test_iface() == nullptr) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }
  if (!system::NetworkInterface(std::string(test_iface())).is_rdma_supported()) {
    GTEST_SKIP() << "no RDMA device on " << test_iface();
  }

  const std::string address = iface_ip(test_iface());
  const Commpass::RemoteNodesList peers{{"a", address + ":13483"}, {"b", address + ":13484"}};
  auto child = test_support::spawn([&] { return responder(test_iface(), peers, 13484, backends::Kind::RDMA); });
  round_trip(test_iface(), peers, 13483, backends::Kind::RDMA, "b");
  EXPECT_EQ(test_support::wait_exit(child, 20s), 0) << test_support::drain(child);
}

TEST(DataPath, AfxdpRoundTripOverAVethPair) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  VethPair veth;
  if (!veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  const Commpass::RemoteNodesList peers{{"a", "10.77.0.1"}, {"b", "10.77.0.2"}};
  // Two handshakes over pipes: the child says it has its own namespace, the parent moves cpv1 into it and says so,
  // the child configures it.
  test_support::Pipe unshared;
  test_support::Pipe ready;
  auto child = test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }
    return responder("cpv1", peers, constants::DEFAULT_PORT, backends::Kind::AFXDP);
  });
  ASSERT_NO_FATAL_FAILURE(test_support::give_far_end(unshared, ready, child));

  round_trip("cpv0", peers, constants::DEFAULT_PORT, backends::Kind::AFXDP, "b");
  EXPECT_EQ(test_support::wait_exit(child, 30s), 0) << test_support::drain(child);
}

// The frames carry this process's port as source and the peer's as destination. Each host's redirect program and
// steering rule take its own port. So two hosts on two ports other than the default reach each other over AF_XDP.
TEST(DataPath, AfxdpRoundTripOverAVethPairOnAnotherPort) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  VethPair veth;
  if (!veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  const Commpass::RemoteNodesList peers{{"a", "10.77.0.1:13303"}, {"b", "10.77.0.2:13305"}};
  test_support::Pipe unshared;
  test_support::Pipe ready;
  auto child = test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }
    return responder("cpv1", peers, 13305, backends::Kind::AFXDP);
  });
  ASSERT_NO_FATAL_FAILURE(test_support::give_far_end(unshared, ready, child));

  round_trip("cpv0", peers, 13303, backends::Kind::AFXDP, "b");
  EXPECT_EQ(test_support::wait_exit(child, 30s), 0) << test_support::drain(child);
}

namespace {
/** The far end multicasts a counter every 50 ms for two seconds over AF_XDP. */
int afxdp_multicaster(const char *iface, const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = port});
  const auto until = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < until) {
    std::uint64_t value = 42;
    (void) node_b.backend().multicast(value);
    (void) node_b.step(50ms);
  }
  return 0;
}
}  // namespace

// A cluster whose processes bound different ports is addressable over AF_XDP, so `multicast` and `broadcast` must
// reach a peer on another port too. They are the unicast loop with each peer's own port, as the UDP backend's
// rule. A broadcast frame to this process's port would be passed to the stack by the peer's redirect.
TEST(DataPath, AfxdpMulticastReachesAPeerOnAnotherPort) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, an AF_XDP socket)";
  }
  VethPair veth;
  if (!veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  const Commpass::RemoteNodesList peers{{"a", "10.77.0.1:13303"}, {"b", "10.77.0.2:13305"}};
  test_support::Pipe unshared;
  test_support::Pipe ready;
  auto child = test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }
    return afxdp_multicaster("cpv1", peers, 13305);
  });
  ASSERT_NO_FATAL_FAILURE(test_support::give_far_end(unshared, ready, child));

  Commpass node_a = Commpass::init("cpv0", peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = 13303});
  std::atomic<bool> got{false};
  node_a.receive<std::uint64_t>([](net::Position, const std::uint64_t &) { return true; },
                                [&](net::Position, std::uint64_t &value) { got = (value == 42); });

  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!got.load() && std::chrono::steady_clock::now() < until) {
    (void) node_a.step(50ms);
  }
  EXPECT_TRUE(got.load()) << "the far end's multicast reached this process on its own port";
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

namespace {
/** The far end multicasts a counter to the cluster's group every 50 ms for two seconds. */
int group_sender(const char *iface, const Commpass::RemoteNodesList &peers, std::uint16_t port,
                 const net::IpAddress &group) {
  Commpass node_b = Commpass::init(
      iface, peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port, .udp_multicast_group = group});
  if (node_b.backend().multicast() == nullptr || !node_b.backend().multicast()->is_group()) {
    return 9;
  }

  const auto until = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < until) {
    std::uint64_t value = 42;
    node_b.backend().multicast(value);
    (void) node_b.step(50ms);
  }
  return 0;
}
}  // namespace

// Two hosts on one port with a group configured. The far end of a veth pair in its own namespace multicasts. This
// end, joined on the pair's near end, receives it. Both ends say the group.
TEST(DataPath, UdpMulticastGroupReachesTheOtherNamespace) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair, a network namespace)";
  }
  VethPair veth;
  if (!veth.created) {
    GTEST_SKIP() << "cannot create a veth pair here";
  }

  const net::IpAddress group("239.255.13.254");
  const Commpass::RemoteNodesList peers{{"a", "10.77.0.1:13615"}, {"b", "10.77.0.2:13615"}};
  test_support::Pipe unshared;
  test_support::Pipe ready;
  auto child = test_support::spawn([&] {
    if (const int failed = test_support::take_far_end(unshared, ready); failed != 0) {
      return failed;
    }
    return group_sender("cpv1", peers, 13615, group);
  });
  ASSERT_NO_FATAL_FAILURE(test_support::give_far_end(unshared, ready, child));

  Commpass node_a = Commpass::init(
      "cpv0", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13615, .udp_multicast_group = group});
  ASSERT_NE(node_a.backend().multicast(), nullptr) << "one port on two hosts: the group";
  EXPECT_TRUE(node_a.backend().multicast()->is_group()) << "one port on two hosts: the group";

  std::atomic<bool> got{false};
  node_a.receive<std::uint64_t>([](net::Position, const std::uint64_t &) { return true; },
                                [&](net::Position, std::uint64_t &value) { got = (value == 42); });

  const auto until = std::chrono::steady_clock::now() + 5s;
  while (!got.load() && std::chrono::steady_clock::now() < until) {
    (void) node_a.step(50ms);
  }
  EXPECT_TRUE(got.load()) << "the far end's multicast reached this end's joined socket";
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}
