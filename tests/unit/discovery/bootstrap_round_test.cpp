#include "discovery/bootstrap.h"
#include "discovery/round.h"
#include "net/oob_header.h"
#include "net/socket.h"
#include "peers.h"
#include "privilege.h"
#include "system/cluster.h"
#include "system/record.h"
#include "system/system.h"
#include "two_process.h"
#include "utils/constants.h"
#include "utils/error.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <net/if.h>
#include <netinet/in.h>
#include <numeric>
#include <optional>
#include <pthread.h>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

// The one bootstrap round: two processes over the loopback, each the other's single peer, with raw datagrams for
// the cases a peer of this library would never send.
namespace {
constexpr std::uint16_t PORT_A = 13490;
constexpr std::uint16_t PORT_B = 13491;
const unsigned LOOPBACK_INDEX = if_nametoindex("lo");

discovery::Round round_for(std::uint16_t local_port, net::OobPhase phase,
                           std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
  return {.phase = phase,
          .label = "Test",
          .ifindex = LOOPBACK_INDEX,
          .local_port = local_port,
          .timeout = timeout,
          .late_hello_reply = std::nullopt};
}

discovery::RoundPeer peer_at(const char *name, std::uint16_t port, mem::ViewBuffer outgoing, std::size_t expected) {
  return {.name = name,
          .endpoint = {.ip = net::IpAddress("127.0.0.1"), .port = port},
          .outgoing = std::move(outgoing),
          .expected = expected};
}

sockaddr_in loopback(std::uint16_t port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return address;
}

/** A raw datagram with an OOB header in front, from one bound socket: what a foreign or misbuilt peer sends. */
bool send_raw(const net::Socket &from, std::uint16_t to_port, net::OobPhase phase, std::uint8_t flag,
              std::span<const std::uint8_t> payload) {
  std::vector<std::uint8_t> datagram(net::OOB_HEADER_SIZE + payload.size());
  const net::OobHeader header{.magic = net::OOB_MAGIC,
                              .version = net::OOB_VERSION,
                              .phase = static_cast<std::uint8_t>(phase),
                              .flag = flag};
  std::memcpy(datagram.data(), &header, net::OOB_HEADER_SIZE);
  std::ranges::copy(payload, datagram.begin() + static_cast<std::ptrdiff_t>(net::OOB_HEADER_SIZE));

  const sockaddr_in target = loopback(to_port);
  return sendto(from.fd(), datagram.data(), datagram.size(), 0, reinterpret_cast<const sockaddr *>(&target),
                sizeof target)
      != -1;
}

/** One datagram, or nothing within the socket's receive timeout: the header and the payload split. */
std::optional<std::pair<net::OobHeader, std::vector<std::uint8_t>>> receive_raw(const net::Socket &socket) {
  std::array<std::uint8_t, 256> buffer{};
  const ssize_t received_bytes = recv(socket.fd(), buffer.data(), buffer.size(), 0);
  if (std::cmp_less(received_bytes, net::OOB_HEADER_SIZE)) {
    return std::nullopt;
  }

  net::OobHeader header{};
  std::memcpy(&header, buffer.data(), net::OOB_HEADER_SIZE);
  return std::make_pair(header,
                        std::vector<std::uint8_t>(buffer.begin() + static_cast<std::ptrdiff_t>(net::OOB_HEADER_SIZE),
                                                  buffer.begin() + received_bytes));
}

net::Socket bound_on(std::uint16_t port, std::chrono::milliseconds receive_timeout) {
  net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  socket.bind_to_device(LOOPBACK_INDEX);
  socket.bind(port, net::IpAddress::ANY);
  socket.set_receive_timeout(receive_timeout);
  return socket;
}
}  // namespace

TEST(BootstrapRound, TwoPeersCompleteOnceEach) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{1, 2, 3, 4, 5, 6, 7, 8};
  std::array<std::uint8_t, 8> theirs{11, 12, 13, 14, 15, 16, 17, 18};

  auto run = [&](std::uint16_t own_port, std::uint16_t other, std::array<std::uint8_t, 8> &out,
                 const std::array<std::uint8_t, 8> &expect) -> int {
    int calls = 0;
    bool matched = false;
    const std::array peers{peer_at("other", other, mem::ViewBuffer(out.data(), out.size()), 8)};

    discovery::run_round(round_for(own_port, net::OobPhase::EXCHANGE, 5s), peers,
                         [&](std::size_t index, const mem::ViewBuffer &payload) {
                           ++calls;
                           matched = index == 0
                               && std::equal(payload.data(), payload.data() + payload.size(), expect.begin(),
                                             expect.end());
                           return true;
                         });

    return calls == 1 && matched ? 0 : 2;
  };

  test_support::Child child = test_support::spawn([&] { return run(PORT_B, PORT_A, theirs, mine); });
  EXPECT_EQ(run(PORT_A, PORT_B, mine, theirs), 0);
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

// A signal that interrupts the round's blocking receive is not a failure of the socket: the round waits on, as the
// leave grace does. A round whose process is signalled through its wait completes like any other. The test sends
// SIGUSR1 without SA_RESTART every few milliseconds, while the peer takes its time.
namespace {
void on_usr1(int /*unused*/) {}
}  // namespace

TEST(BootstrapRound, ASignalInterruptingTheReceiveDoesNotEndTheRound) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{1, 2, 3, 4, 5, 6, 7, 8};
  std::array<std::uint8_t, 8> theirs{11, 12, 13, 14, 15, 16, 17, 18};

  test_support::Child child = test_support::spawn([&] {
    std::this_thread::sleep_for(400ms);  // the parent waits through several interrupted receives first

    int calls = 0;
    const std::array peers{peer_at("other", PORT_A, mem::ViewBuffer(theirs.data(), theirs.size()), 8)};
    discovery::run_round(round_for(PORT_B, net::OobPhase::EXCHANGE, 5s), peers,
                         [&](std::size_t, const mem::ViewBuffer &) {
                           ++calls;
                           return true;
                         });
    return calls == 1 ? 0 : 2;
  });

  struct sigaction action{};
  action.sa_handler = on_usr1;  // no SA_RESTART: the receive returns EINTR
  sigemptyset(&action.sa_mask);
  struct sigaction previous{};
  ASSERT_EQ(sigaction(SIGUSR1, &action, &previous), 0);

  std::atomic<bool> stop{false};
  const pthread_t waiter = pthread_self();
  std::thread signaller([&] {
    while (!stop.load()) {
      pthread_kill(waiter, SIGUSR1);
      std::this_thread::sleep_for(5ms);
    }
  });

  int calls = 0;
  const std::array peers{peer_at("other", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  EXPECT_NO_THROW(discovery::run_round(round_for(PORT_A, net::OobPhase::EXCHANGE, 5s), peers,
                                       [&](std::size_t, const mem::ViewBuffer &) {
                                         ++calls;
                                         return true;
                                       }))
      << "an interrupted receive ended the round";

  stop.store(true);
  signaller.join();
  sigaction(SIGUSR1, &previous, nullptr);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

TEST(BootstrapRound, AWrongSizedReplyIsDroppedAndTheDeadlineNamesThePeer) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // The child answers every datagram with a reply of the right phase and flag that carries 4 bytes where 8 are
  // expected. It does so for three seconds, then exits.
  test_support::Child child = test_support::spawn([&] {
    const net::Socket socket = bound_on(PORT_B, 100ms);
    const auto until = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < until) {
      std::array<std::uint8_t, 64> buffer{};
      sockaddr_in from{};
      socklen_t from_length = sizeof from;
      const ssize_t received_bytes =
          recvfrom(socket.fd(), buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&from), &from_length);
      if (received_bytes < 0) {
        continue;
      }

      std::array<std::uint8_t, net::OOB_HEADER_SIZE + 4> reply{};
      const net::OobHeader header{.magic = net::OOB_MAGIC,
                                  .version = net::OOB_VERSION,
                                  .phase = static_cast<std::uint8_t>(net::OobPhase::EXCHANGE),
                                  .flag = 1};
      std::memcpy(reply.data(), &header, net::OOB_HEADER_SIZE);
      (void) sendto(socket.fd(), reply.data(), reply.size(), 0, reinterpret_cast<sockaddr *>(&from), from_length);
    }
    return 0;
  });

  std::array<std::uint8_t, 8> mine{};
  int calls = 0;
  const std::array peers{peer_at("wrong-size", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};

  try {
    discovery::run_round(round_for(PORT_A, net::OobPhase::EXCHANGE, 700ms), peers,
                         [&](std::size_t, const mem::ViewBuffer &) {
                           ++calls;
                           return true;
                         });
    FAIL() << "the round must time out: no reply ever had the expected size";
  } catch (const std::runtime_error &e) {
    EXPECT_NE(std::string(e.what()).find("still missing"), std::string::npos) << e.what();
    EXPECT_NE(std::string(e.what()).find("wrong-size"), std::string::npos) << e.what();
  }

  EXPECT_EQ(calls, 0) << "a short payload must never reach the callback";
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0);
}

TEST(BootstrapRound, ALateDiscoveryHelloIsAnsweredWithTheRecord) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // A round in the EXCHANGE phase that was given a record answers a late hello with it. The hello is a DISCOVERY
  // datagram with flag=0 and a payload of the record's size, from a peer of the round. The answer carries the
  // record with flag=1.
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> record{};
  std::ranges::iota(record, static_cast<std::uint8_t>(1));

  test_support::Child straggler = test_support::spawn([&] {
    // Any payload of the record's size: the round answers before it looks inside.
    const std::array<std::uint8_t, system::DiscoveryRecord::SIZE> hello{};
    std::this_thread::sleep_for(200ms);  // the parent's round is up
    const net::Socket socket = bound_on(PORT_B, 2000ms);
    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 0, hello)) {
      return 4;
    }

    const auto answer = receive_raw(socket);
    if (!answer.has_value()) {
      return 2;
    }

    const auto &[header, payload] = *answer;
    const bool discovery_reply = net::oob_header_accept(header, net::OobPhase::DISCOVERY) && header.flag == 1;
    return discovery_reply && std::ranges::equal(payload, record) ? 0 : 3;
  });

  std::array<std::uint8_t, 8> mine{};
  const std::array peers{peer_at("straggler", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  discovery::Round round = round_for(PORT_A, net::OobPhase::EXCHANGE, 1500ms);
  round.late_hello_reply = mem::ViewBuffer(record.data(), record.size());
  EXPECT_THROW(discovery::run_round(round, peers, [](std::size_t, const mem::ViewBuffer &) { return true; }),
               commpass::EnvironmentError);  // the straggler never joins the exchange: the timeout is expected

  EXPECT_EQ(test_support::wait_exit(straggler, 10s), 0) << test_support::drain(straggler);
}

TEST(BootstrapRound, ARejectedPayloadKeepsThePeerPending) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // The child answers every datagram with two of the right phase and size, an initial (flag=0) then a reply
  // (flag=1), in that order from one socket. They are the two a real peer sends, without the race of which process
  // bound first. Rejecting the first keeps the peer pending; the second completes it.
  test_support::Child child = test_support::spawn([&] {
    const net::Socket socket = bound_on(PORT_B, 100ms);
    const std::array<std::uint8_t, 8> payload{9, 9, 9, 9, 9, 9, 9, 9};
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < until) {
      std::array<std::uint8_t, 64> buffer{};
      sockaddr_in from{};
      socklen_t from_length = sizeof from;
      if (recvfrom(socket.fd(), buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&from), &from_length)
          < 0) {
        continue;
      }

      const auto port = static_cast<std::uint16_t>(ntohs(from.sin_port));
      if (!send_raw(socket, port, net::OobPhase::EXCHANGE, 0, payload)
          || !send_raw(socket, port, net::OobPhase::EXCHANGE, 1, payload)) {
        return 4;
      }
    }
    return 0;
  });

  std::array<std::uint8_t, 8> mine{};
  int calls = 0;
  std::vector<std::uint8_t> seen;
  const std::array peers{peer_at("b", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  discovery::run_round(round_for(PORT_A, net::OobPhase::EXCHANGE, 5s), peers,
                       [&](std::size_t, mem::ViewBuffer payload) {
                         seen.push_back(payload[0]);
                         return ++calls >= 2;
                       });

  EXPECT_EQ(calls, 2);
  EXPECT_EQ(seen, (std::vector<std::uint8_t>{9, 9}));
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

// A reply longer than expected is dropped too. The receive buffer would truncate it to exactly the expected size,
// and its prefix would be parsed as a record. The size check must see the real length (MSG_TRUNC).
TEST(BootstrapRound, AnOversizedReplyIsDroppedAndTheDeadlineNamesThePeer) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // The discovery round's size: the receive buffer holds exactly a datagram of it, so a longer one is cut to it.
  static constexpr std::size_t EXPECTED = system::DiscoveryRecord::SIZE;

  test_support::Child child = test_support::spawn([&] {
    const net::Socket socket = bound_on(PORT_B, 100ms);
    const std::array<std::uint8_t, EXPECTED + 4> payload{};
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < until) {
      std::array<std::uint8_t, 64> buffer{};
      sockaddr_in from{};
      socklen_t from_length = sizeof from;
      if (recvfrom(socket.fd(), buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&from), &from_length)
          < 0) {
        continue;
      }

      if (!send_raw(socket, static_cast<std::uint16_t>(ntohs(from.sin_port)), net::OobPhase::EXCHANGE, 1, payload)) {
        return 4;
      }
    }
    return 0;
  });

  std::array<std::uint8_t, EXPECTED> mine{};
  int calls = 0;
  const std::array peers{peer_at("oversized", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), EXPECTED)};

  try {
    discovery::run_round(round_for(PORT_A, net::OobPhase::EXCHANGE, 700ms), peers,
                         [&](std::size_t, const mem::ViewBuffer &) {
                           ++calls;
                           return true;
                         });
    FAIL() << "the round must time out: no reply ever had the expected size";
  } catch (const std::runtime_error &e) {
    EXPECT_NE(std::string(e.what()).find("oversized"), std::string::npos) << e.what();
  }

  EXPECT_EQ(calls, 0) << "a truncated payload must never reach the callback";
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0);
}

// The vector form's contract is one payload for every peer, or one per position, self's slot included. A count
// that matches neither throws `LogicError` (`bad-argument`): an assert would let a release build index out of
// bounds. Two payloads for a cluster of three positions match neither form.
TEST(BootstrapRound, ExchangeRefusesAPayloadCountThatMatchesNoPeerCount) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster, {{.name = "a", .ip = "127.0.0.2"}, {.name = "b", .ip = "127.0.0.3"}});
  cluster.add_remote(test_support::make_remote({.name = "a", .ip = "127.0.0.2"}));
  cluster.add_remote(test_support::make_remote({.name = "b", .ip = "127.0.0.3"}));

  std::array<std::uint8_t, 4> word{};
  const mem::ViewBuffer one(word.data(), word.size());
  ASSERT_EQ(cluster.size(), 3U);
  EXPECT_THROW(discovery::exchange(cluster, std::vector<mem::ViewBuffer>{one, one},
                                   [](const system::RemoteSystem &, const mem::ViewBuffer &) {}),
               commpass::LogicError);
}

// A round that ends when it has heard every peer can strand one: hearing says nothing about whether every peer has
// heard this node. A peer whose copy of this node's hello and whose reply were both lost re-sends its hello. A node
// that has left (pingpong's bystanders exit right after init) can never answer it. A peer's flag=1 reply is the
// proof it has this node's payload, since it answers a hello it received. So the round ends when every peer has
// confirmed. It re-sends its hello to a heard peer that has not: at once when the last peer is heard, then at
// every tick. It keeps answering hellos meanwhile, and gives up only after BOOTSTRAP_LINGER_TICKS quiet ticks.
namespace {
// A peer whose copy of this node's hello was lost: it drops the hello, sends its own, and only a later datagram
// from this node can tell it anything.
struct StrandedPeer {
  static int body(std::uint16_t own_port, std::uint16_t them, std::span<const std::uint8_t> theirs,
                  std::span<const std::uint8_t> expected_reply, std::chrono::milliseconds silence) {
    const net::Socket socket = bound_on(own_port, 300ms);
    const auto hello = receive_raw(socket);
    if (!hello.has_value() || hello->first.flag != 0) {
      return 4;  // this node's hello, dropped: "lost"
    }

    if (!send_raw(socket, them, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 5;
    }

    std::this_thread::sleep_for(silence);  // a round that ended on hearing has left by now
    if (!send_raw(socket, them, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 6;  // the peer's retransmit tick
    }

    bool got_reply = false;
    bool asked_again = false;
    const auto give_up = std::chrono::steady_clock::now() + 2000ms;
    while (std::chrono::steady_clock::now() < give_up && !(got_reply && asked_again)) {
      const auto datagram = receive_raw(socket);
      if (!datagram.has_value() || !net::oob_header_accept(datagram->first, net::OobPhase::DISCOVERY)) {
        continue;
      }
      if (datagram->first.flag == 0) {  // this node asked again: answer, as a real peer does
        asked_again = true;
        (void) send_raw(socket, them, net::OobPhase::DISCOVERY, 1, theirs);
      } else if (std::equal(datagram->second.begin(), datagram->second.end(), expected_reply.begin(),
                            expected_reply.end())) {
        got_reply = true;  // the answer to the re-sent hello: the peer is not stranded
      }
    }

    if (!got_reply) {
      return 2;
    }
    return asked_again ? 0 : 7;
  }
};
}  // namespace

TEST(BootstrapRound, AHeardPeerThatHasNotConfirmedIsAskedAgainAndAnsweredBeforeTheRoundLeaves) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{};
  std::ranges::iota(mine, static_cast<std::uint8_t>(10));
  std::array<std::uint8_t, 8> theirs{};
  std::ranges::iota(theirs, static_cast<std::uint8_t>(20));

  test_support::Child peer =
      test_support::spawn([&] { return StrandedPeer::body(PORT_B, PORT_A, theirs, mine, 200ms); });
  std::this_thread::sleep_for(100ms);  // the peer is bound

  const std::array peers{peer_at("peer", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  int accepted = 0;
  discovery::run_round(round_for(PORT_A, net::OobPhase::DISCOVERY, 3000ms), peers,
                       [&](std::size_t, const mem::ViewBuffer &) {
                         ++accepted;
                         return true;
                       });

  EXPECT_EQ(accepted, 1);
  EXPECT_EQ(test_support::wait_exit(peer, 10s), 0)
      << "2: the peer's re-sent hello went unanswered (stranded); 7: this node never asked again; "
      << test_support::drain(peer);
}

TEST(BootstrapRound, TheRoundLeavesAfterTheLingerTicksWhenAHeardPeerNeverConfirms) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{};
  std::ranges::iota(mine, static_cast<std::uint8_t>(10));

  test_support::Child peer = test_support::spawn([&] {
    // A peer that is heard once and then answers nothing (gone, or a link that drops everything): the round must
    // not wait for it for ever.
    const net::Socket socket = bound_on(PORT_B, 200ms);
    std::array<std::uint8_t, 8> theirs{};
    std::ranges::iota(theirs, static_cast<std::uint8_t>(20));

    const auto hello = receive_raw(socket);
    if (!hello.has_value()) {
      return 4;
    }
    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 5;
    }

    const auto give_up = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < give_up) {
      (void) receive_raw(socket);  // dropped
    }
    return 0;
  });
  std::this_thread::sleep_for(100ms);

  const std::array peers{peer_at("peer", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  int accepted = 0;
  const auto started = std::chrono::steady_clock::now();
  testing::internal::CaptureStdout();
  discovery::run_round(round_for(PORT_A, net::OobPhase::DISCOVERY), peers, [&](std::size_t, const mem::ViewBuffer &) {
    ++accepted;
    return true;
  });  // no deadline: the linger's own bound ends it
  const auto took = std::chrono::steady_clock::now() - started;
  const std::string captured = testing::internal::GetCapturedStdout();

  EXPECT_EQ(accepted, 1);
  EXPECT_GE(took, constants::BOOTSTRAP_LINGER_TICKS * constants::BOOTSTRAP_RETRANSMIT)
      << "the round left before its linger ticks had passed";
  EXPECT_LT(took, 1500ms) << "the linger is bounded";
  EXPECT_NE(captured.find("peer"), std::string::npos) << "the peer that never confirmed is not named: " << captured;
  EXPECT_EQ(test_support::wait_exit(peer, 10s), 0) << test_support::drain(peer);
}

TEST(BootstrapRound, AConfirmedRoundLeavesAtOnce) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{};
  std::ranges::iota(mine, static_cast<std::uint8_t>(10));

  test_support::Child peer = test_support::spawn([&] {
    // The ordinary peer: answers the hello (the confirmation) and sends its own.
    const net::Socket socket = bound_on(PORT_B, 2000ms);
    std::array<std::uint8_t, 8> theirs{};
    std::ranges::iota(theirs, static_cast<std::uint8_t>(20));

    const auto hello = receive_raw(socket);
    if (!hello.has_value() || hello->first.flag != 0) {
      return 4;
    }

    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 1, theirs)) {
      return 5;
    }
    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 6;
    }

    (void) receive_raw(socket);  // the reply to its hello
    return 0;
  });
  std::this_thread::sleep_for(100ms);

  const std::array peers{peer_at("peer", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  int accepted = 0;
  const auto started = std::chrono::steady_clock::now();
  discovery::run_round(round_for(PORT_A, net::OobPhase::DISCOVERY, 3000ms), peers,
                       [&](std::size_t, const mem::ViewBuffer &) {
                         ++accepted;
                         return true;
                       });
  const auto took = std::chrono::steady_clock::now() - started;

  EXPECT_EQ(accepted, 1);
  EXPECT_LT(took, constants::BOOTSTRAP_RETRANSMIT) << "a confirmed round waited for a tick";
  EXPECT_EQ(test_support::wait_exit(peer, 10s), 0) << test_support::drain(peer);
}

// One lost reply. A's hello reaches B. B's reply to it is lost. B's own hello reaches A. A replies and, having
// heard everyone but confirmed by nobody, re-asks B at once: the two datagrams leave back-to-back. B gets A's
// reply: it has already replied to A, it is confirmed, it is done. If B left on the spot, A's re-sent hello would
// land on a closed socket. A would linger its ticks and warn that B is stranded, and B is not. So a round that is
// done drains its socket for a short grace and answers the hellos that arrive, before it leaves. Here the round
// is B.
TEST(BootstrapRound, ADoneRoundAnswersTheHelloThatArrivesWithTheReplyBeforeItLeaves) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  std::array<std::uint8_t, 8> mine{};
  std::ranges::iota(mine, static_cast<std::uint8_t>(10));

  test_support::Child peer_a = test_support::spawn([&] {
    // A sends its hello first. B's reply to it is "lost" (dropped here). A answers B's hello with a reply and a
    // re-sent hello back-to-back, as the round does when it has heard everyone but has no confirmation yet. Then
    // A needs B's reply to that hello.
    const net::Socket socket = bound_on(PORT_B, 2000ms);
    std::array<std::uint8_t, 8> theirs{};
    std::ranges::iota(theirs, static_cast<std::uint8_t>(20));

    std::this_thread::sleep_for(100ms);  // the round is up
    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 4;
    }

    bool hello_seen = false;
    const auto give_up = std::chrono::steady_clock::now() + 2000ms;
    while (!hello_seen && std::chrono::steady_clock::now() < give_up) {
      const auto datagram = receive_raw(socket);
      if (datagram.has_value() && datagram->first.flag == 0) {
        hello_seen = true;  // B's hello; B's reply(1) to our hello is dropped as "lost"
      }
    }
    if (!hello_seen) {
      return 5;
    }

    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 1, theirs)) {
      return 6;  // the reply: B is confirmed by it
    }
    if (!send_raw(socket, PORT_A, net::OobPhase::DISCOVERY, 0, theirs)) {
      return 7;  // the re-sent hello, right behind
    }

    const auto until = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < until) {
      const auto datagram = receive_raw(socket);
      if (datagram.has_value() && datagram->first.flag == 1
          && std::equal(datagram->second.begin(), datagram->second.end(), mine.begin(), mine.end())) {
        return 0;  // answered after B was done
      }
    }
    return 2;  // the round left without answering: A would linger and warn
  });

  const std::array peers{peer_at("a", PORT_B, mem::ViewBuffer(mine.data(), mine.size()), 8)};
  int accepted = 0;
  testing::internal::CaptureStdout();
  discovery::run_round(round_for(PORT_A, net::OobPhase::DISCOVERY, 3000ms), peers,
                       [&](std::size_t, const mem::ViewBuffer &) {
                         ++accepted;
                         return true;
                       });
  const std::string captured = testing::internal::GetCapturedStdout();

  EXPECT_EQ(accepted, 1);
  EXPECT_EQ(captured.find("never confirming"), std::string::npos) << "B warned though it was confirmed: " << captured;
  EXPECT_EQ(test_support::wait_exit(peer_a, 10s), 0)
      << "2: the re-sent hello went unanswered; " << test_support::drain(peer_a);
}
