// AF_XDP on every queue of its set. A veth pair with four queues and no flow steering: the request is empty, so
// the set is every queue, and the backend binds one socket per queue. On a veth the sender's transmit queue, chosen
// by the flow hash, is the receiver's receive queue. So the peer's one flow lands on one queue. The peer is an
// AF_XDP instance too: an explicit AF_XDP needs every record to carry the XDP probe. Sixty-four extra flows spread
// over all four queues: raw datagrams from ephemeral ports, shaped as frames so the redirect takes them, dropped as
// foreign in user space and counted. The peer's burst arrives in full and every socket sees frames.
#include "afxdp_access.h"
#include "backends/afxdp/backend.h"
#include "backends/backend.h"
#include "commpass.h"
#include "conformance.h"
#include "meta/payload_tag.h"
#include "net/header/frame_header.h"
#include "shell.h"
#include "two_process.h"
#include "utils/constants.h"
#include "utils/error.h"

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <sched.h>
#include <string>
#include <sys/mount.h>
#include <sys/socket.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;
using test_support::shell;
using test_support::conformance::BURST;
using test_support::conformance::Numbered;

namespace {
constexpr unsigned QUEUES = 4;
constexpr int RAW_SOCKETS = 64;
constexpr int RAW_PER_SOCKET = 4;
constexpr std::uint16_t PEER_PORT = 13602;

/** A veth pair with `QUEUES` queues on each end (ip-link's numrxqueues / numtxqueues). */
struct MultiQueueVeth {
  bool created{false};

  MultiQueueVeth() {
    created =
        shell(
            "ip link add cpq0 numrxqueues 4 numtxqueues 4 type veth peer name cpq1 numrxqueues 4 numtxqueues 4 >/dev/null 2>&1")
        == 0;
  }

  ~MultiQueueVeth() {
    if (created) {
      shell("ip link del cpq0 >/dev/null 2>&1");
    }
  }

  MultiQueueVeth(const MultiQueueVeth &) = delete;
  MultiQueueVeth &operator=(const MultiQueueVeth &) = delete;
};

/** Sixty-four flows of frames nobody registered for: shaped for the redirect (a frame header after the UDP header),
 * from ephemeral ports. \return the datagrams sent */
int raw_flows(const char *to_ip, std::uint16_t to_port) {
  int sent = 0;
  std::array<std::uint8_t, net::FrameHeader::size + sizeof(Numbered)> bytes{};
  net::FrameHeader header;
  header.set_tag(meta::tag_of<Numbered>()).set_sender(net::Position{1}).set_length(sizeof(Numbered));
  std::memcpy(bytes.data(), &header, net::FrameHeader::size);

  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_port = htons(to_port);
  inet_pton(AF_INET, to_ip, &destination.sin_addr);

  // One unbound socket per flow: the kernel gives each an ephemeral source port of its own.
  for (int i = 0; i < RAW_SOCKETS; ++i) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
      return sent;
    }
    for (int number = 0; number < RAW_PER_SOCKET; ++number) {
      if (::sendto(fd, bytes.data(), bytes.size(), 0, reinterpret_cast<const sockaddr *>(&destination),
                   sizeof(destination))
          == static_cast<ssize_t>(bytes.size())) {
        ++sent;
      }
      std::this_thread::sleep_for(200us);
    }
    ::close(fd);
  }

  return sent;
}

/** The far end: an AF_XDP peer in its own namespace sends the conformance burst, then the raw flows through its kernel
 * stack. */
int far_end(const test_support::Pipe &unshared, const test_support::Pipe &ready,
            const Commpass::RemoteNodesList &peers) {
  if (unshare(CLONE_NEWNET) != 0) {
    return 5;
  }
  if (write(unshared.write_end, "u", 1) != 1) {
    return 6;
  }

  char byte = 0;
  if (read(ready.read_end, &byte, 1) != 1) {
    return 7;
  }
  if (shell("ip link set lo up && ip addr add 10.77.1.2/24 dev cpq1 && ip link set cpq1 up") != 0) {
    return 8;
  }

  Commpass sender =
      Commpass::init("cpq1", peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = PEER_PORT});
  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < BURST; ++number) {
    Numbered message{number};
    (void) sender.backend().send(sender.cluster().position("r"), message);
    std::this_thread::sleep_for(1ms);
  }

  if (raw_flows("10.77.1.1", constants::DEFAULT_PORT) != RAW_SOCKETS * RAW_PER_SOCKET) {
    return 9;
  }
  std::this_thread::sleep_for(500ms);
  return 0;
}

/**
 * A cluster frame of `s` as raw IP from its endpoint: 10.77.1.2:13602, the Numbered tag, `s`'s position.
 * It is what a sender on CPU 0 puts on cpq1's transmit queue 3 under XPS, so it lands on the receiver's queue 3.
 * \return whether it left
 */
bool raw_cluster_frame(std::uint64_t number) {
  struct __attribute__((packed)) Datagram {
    iphdr ip;
    udphdr udp;
    std::array<std::uint8_t, net::FrameHeader::size> header;
    Numbered payload;
  } datagram{};

  datagram.ip.version = 4;
  datagram.ip.ihl = 5;
  datagram.ip.tot_len = htons(sizeof(Datagram));
  datagram.ip.ttl = 64;
  datagram.ip.protocol = IPPROTO_UDP;
  inet_pton(AF_INET, "10.77.1.2", &datagram.ip.saddr);
  inet_pton(AF_INET, "10.77.1.1", &datagram.ip.daddr);
  datagram.udp.source = htons(PEER_PORT);
  datagram.udp.dest = htons(constants::DEFAULT_PORT);
  datagram.udp.len = htons(sizeof(Datagram) - sizeof(iphdr));

  net::FrameHeader header;
  header.set_tag(meta::tag_of<Numbered>())
      .set_sender(net::Position{1})
      .set_length(sizeof(Numbered));  // s sorts after r: position 1
  std::memcpy(datagram.header.data(), &header, net::FrameHeader::size);
  datagram.payload.n = number;

  const int fd = ::socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
  if (fd < 0) {
    return false;
  }
  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_addr.s_addr = datagram.ip.daddr;
  const bool left = ::sendto(fd, &datagram, sizeof(datagram), 0, reinterpret_cast<const sockaddr *>(&destination),
                             sizeof(destination))
      == static_cast<ssize_t>(sizeof(datagram));
  ::close(fd);
  return left;
}

/** The raw cluster frames the far end on queue 3 sends, one every 30 ms. */
constexpr std::uint64_t RAW_FRAMES = 8;

/**
 * The far end whose sends land on the receiver's queue 3:
 * - a private mount namespace with sysfs remounted, so it shows the new network namespace's devices;
 * - XPS of cpq1's tx-3 queue onto CPU 0, and this thread on CPU 0;
 * - an AF_XDP instance for the record (an explicit AF_XDP needs every record to carry the XDP probe);
 * - then `RAW_FRAMES` raw cluster frames, and the loop served until the parent's byte (the acks come back to
 *   it).
 */
int far_end_on_queue_3(const test_support::Pipe &unshared, const test_support::Pipe &ready,
                       const test_support::Pipe &done, const Commpass::RemoteNodesList &peers) {
  if (unshare(CLONE_NEWNET | CLONE_NEWNS) != 0) {
    return 5;
  }
  if (write(unshared.write_end, "u", 1) != 1) {
    return 6;
  }

  char byte = 0;
  if (read(ready.read_end, &byte, 1) != 1) {
    return 7;
  }
  if (shell("ip link set lo up && ip addr add 10.77.1.2/24 dev cpq1 && ip link set cpq1 up") != 0) {
    return 8;
  }

  // The mount namespace made private, then sysfs remounted: /sys shows this network namespace's devices.
  if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
    return 10;
  }
  if (mount("sysfs", "/sys", "sysfs", 0, nullptr) != 0) {
    return 11;
  }

  const int xps = ::open("/sys/class/net/cpq1/queues/tx-3/xps_cpus", O_WRONLY);
  if (xps < 0) {
    return 12;
  }
  const bool mapped = write(xps, "1", 1) == 1;  // CPU 0 sends on transmit queue 3
  ::close(xps);
  if (!mapped) {
    return 13;
  }

  cpu_set_t cpu0;
  CPU_ZERO(&cpu0);
  CPU_SET(0, &cpu0);
  if (sched_setaffinity(0, sizeof(cpu0), &cpu0) != 0) {
    return 14;
  }

  Commpass sender =
      Commpass::init("cpq1", peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = PEER_PORT});
  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < RAW_FRAMES; ++number) {
    if (!raw_cluster_frame(number)) {
      return 15;
    }
    std::this_thread::sleep_for(30ms);
  }

  while (read(done.read_end, &byte, 1) != 1) {
    (void) sender.step(10ms);
  }
  return 0;
}

struct RigOnQueue3 {
  MultiQueueVeth veth;
  const Commpass::RemoteNodesList peers{{"r", "10.77.1.1"}, {"s", "10.77.1.2:13602"}};
  test_support::Pipe unshared, ready, done;
  test_support::Child child{test_support::spawn([&] { return far_end_on_queue_3(unshared, ready, done, peers); })};
  bool wired{false};

  RigOnQueue3() {
    char byte = 0;
    if (!veth.created || read(unshared.read_end, &byte, 1) != 1) {
      return;
    }

    if (shell("ip link set cpq1 netns " + std::to_string(child.pid)) != 0) {
      return;
    }
    if (shell("ip addr add 10.77.1.1/24 dev cpq0 && ip link set cpq0 up") != 0) {
      return;
    }

    wired = write(ready.write_end, "g", 1) == 1;
  }

  ~RigOnQueue3() {
    const ssize_t told = write(done.write_end, "d", 1);
    static_cast<void>(told);
  }
};

struct Rig {
  MultiQueueVeth veth;
  const Commpass::RemoteNodesList peers{{"r", "10.77.1.1"}, {"s", "10.77.1.2:13602"}};
  test_support::Pipe unshared, ready;
  test_support::Child child{test_support::spawn([&] { return far_end(unshared, ready, peers); })};
  bool wired{false};

  Rig() {
    char byte = 0;
    if (!veth.created || read(unshared.read_end, &byte, 1) != 1) {
      return;
    }

    if (shell("ip link set cpq1 netns " + std::to_string(child.pid)) != 0) {
      return;
    }
    if (shell("ip addr add 10.77.1.1/24 dev cpq0 && ip link set cpq0 up") != 0) {
      return;
    }

    wired = write(ready.write_end, "g", 1) == 1;
  }
};
}  // namespace

TEST(AfxdpMultiQueue, EveryQueueOfAnUnsteeredVethGetsASocketAndFrames) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair with four queues, AF_XDP sockets)";
  }
  Rig rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair with four queues here";
  }
  ASSERT_TRUE(rig.wired);

  Commpass receiver = Commpass::init(
      "cpq0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &backend = dynamic_cast<backends::afxdp::Backend &>(receiver.backend());
  EXPECT_EQ(backend.queue_set().mask, 0xFU) << "no steering on a veth: every queue is the set";
  EXPECT_FALSE(backend.queue_set().steered);
  ASSERT_EQ(test_support::AfxdpAccess::sockets(backend), QUEUES) << "one socket per queue";
  for (unsigned queue = 0; queue < QUEUES; ++queue) {
    EXPECT_EQ(test_support::AfxdpAccess::queue_of(backend, queue), queue);
  }

  std::uint64_t received = 0;
  receiver.receive<Numbered>(std::true_type{}, [&](net::Position, Numbered &) { ++received; });
  const auto give_up = std::chrono::steady_clock::now() + 8s;
  while ((received < BURST
          || receiver.backend().stats().foreign < static_cast<std::uint64_t>(RAW_SOCKETS) * RAW_PER_SOCKET)
         && std::chrono::steady_clock::now() < give_up) {
    (void) receiver.step(10ms);
  }

  EXPECT_EQ(received, BURST) << "the peer's burst did not arrive in full";
  EXPECT_EQ(receiver.backend().stats().foreign, static_cast<std::uint64_t>(RAW_SOCKETS * RAW_PER_SOCKET))
      << "the raw flows did not all reach user space: a queue without a socket drops its flows";
  for (unsigned queue = 0; queue < QUEUES; ++queue) {
    EXPECT_GT(test_support::AfxdpAccess::received_on(backend, queue), 0U)
        << "no frame reached the socket of queue " << queue;
  }

  EXPECT_EQ(test_support::wait_exit(rig.child, 20s), 0) << test_support::drain(rig.child);
}

// The guard that keeps a re-sent frame off the fill ring must be the backend's: every send goes through the first
// socket while a frame may arrive on any. An `ack` of a frame received on queue 3 re-sends it from socket 0's TX
// ring, and socket 3 must not re-post it. After every step that delivered a frame, that frame is on no fill ring
// (the TX wake-up is held, so the TX ring keeps it).
TEST(AfxdpMultiQueue, AFrameReSentFromAnotherQueuesSocketLeavesItsFillRing) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "needs root (a veth pair with four queues, AF_XDP sockets, a raw socket)";
  }
  RigOnQueue3 rig;
  if (!rig.veth.created) {
    GTEST_SKIP() << "cannot create a veth pair with four queues here";
  }
  ASSERT_TRUE(rig.wired);

  Commpass receiver = Commpass::init(
      "cpq0", rig.peers, Commpass::Options{.backend = backends::Kind::AFXDP, .port = constants::DEFAULT_PORT});
  auto &backend = dynamic_cast<backends::afxdp::Backend &>(receiver.backend());
  ASSERT_EQ(test_support::AfxdpAccess::sockets(backend), QUEUES);

  // The TX wake-up is held, so the acks stay on the TX ring. Otherwise a veth in copy mode completes a transmit
  // at once, and the frame comes back through the pool legitimately. So a frame on a fill ring is one the socket
  // re-posted.
  test_support::AfxdpAccess::hold_tx_kick(backend);

  std::vector<std::size_t> slots;
  receiver.receive<Numbered>(std::true_type{},
                             [&](net::Position, Numbered &, net::Frame<> &frame) { slots.push_back(frame.slot()); });
  receiver.ack<Numbered>(std::true_type{}, [](net::Position, Numbered &) {
  });  // the re-send from inside the callback, through the sending socket

  std::size_t checked = 0;
  const auto give_up = std::chrono::steady_clock::now() + 10s;
  while (slots.size() < RAW_FRAMES && std::chrono::steady_clock::now() < give_up) {
    const std::size_t before = slots.size();
    (void) receiver.step(10ms);
    for (std::size_t i = before; i < slots.size(); ++i) {
      EXPECT_FALSE(test_support::AfxdpAccess::fill_ring_holds(backend, slots[i]))
          << "frame " << i << ", re-sent by the ack, was re-posted to a fill ring while the TX ring owns it";
      ++checked;
    }
  }

  EXPECT_EQ(slots.size(), RAW_FRAMES) << "the far end's frames did not all arrive";
  EXPECT_EQ(checked, RAW_FRAMES);
  EXPECT_GE(test_support::AfxdpAccess::received_on(backend, 3), RAW_FRAMES)
      << "the frames did not arrive on queue 3: XPS did not pin the far end's flow there";

  const ssize_t told = write(rig.done.write_end, "d", 1);
  static_cast<void>(told);
  EXPECT_EQ(test_support::wait_exit(rig.child, 20s), 0) << test_support::drain(rig.child);
}
