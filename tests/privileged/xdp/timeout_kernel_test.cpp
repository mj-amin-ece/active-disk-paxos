#include "commpass.h"
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/update.h"
#include "two_process.h"
#include "xdp/attach_mode.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Probe {
  std::int32_t first_field;
  std::int32_t second_field;
};

struct Quit {
  std::uint64_t magic;
};

constexpr std::uint64_t QUIT = 0x5155495421212123ULL;

struct Silence : public commpass::State {
  std::uint64_t expiries{};
  Silence() = default;
};

/** A peer that lives for discovery and the receiver's word, and sends nothing else. */
int silent_peer(const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass sender_node = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
  bool quit = false;
  sender_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                            [&](net::Position, Quit &) { quit = true; });

  const auto give_up = std::chrono::steady_clock::now() + 25s;
  while (!quit && std::chrono::steady_clock::now() < give_up) {
    (void) sender_node.step(100ms);
  }
  return quit ? 0 : 4;
}

/** The receiver's word to a peer, a few copies: the peer stops on the first it sees. */
void say_quit(Commpass &instance, const std::string &peer) {
  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {
    instance.backend().send(instance.cluster().position(peer), quit);
    std::this_thread::sleep_for(100ms);
  }
}
}  // namespace

// The kernel timer is armed at registration (a syscall program the kernel runs once), so a peer that never sends
// its first heartbeat is suspected too. A timer armed by the first matching packet only would never suspect a
// silent peer.
TEST(TimeoutKernel, TheTimerFiresWithoutAFirstPacket) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }
  if (!xdp::syscall_programs_supported()) {
    GTEST_SKIP() << "this kernel has no syscall programs: the timer is armed by the first packet";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13541"}, {"s", "127.0.0.1:13542"}};
  test_support::Child sender = test_support::spawn([&] { return silent_peer(peers, 13542); });

  Commpass receiver_node =
      Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13541});
  const auto silence = receiver_node.create_state<Silence>();
  receiver_node.timeout_kernel<Probe>(200ms, meta::Condition::none(),
                                      {U("{} = {} + 1", &Silence::expiries, &Silence::expiries)});

  // No Probe ever arrives, so the expiry runs in the kernel on its own. The receiver only steps its loop and reads
  // the state. The data socket answers the sender's discovery straggler.
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  while (silence->expiries == 0 && std::chrono::steady_clock::now() < deadline) {
    (void) receiver_node.step(10ms);
  }
  EXPECT_GE(silence->expiries, 1U) << "the timer was armed at registration: it fires without a first packet";

  say_quit(receiver_node, "s");
  EXPECT_EQ(test_support::wait_exit(sender, 30s), 0) << test_support::drain(sender);
}

// The timeout program's RETX swaps the addresses, the ports and the sender like the receive program. An echo with
// its addresses unswapped never reaches a UDP sender.
TEST(TimeoutKernel, TheEchoOfATimeoutRoutineReachesTheSender) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13551"}, {"s", "127.0.0.1:13552"}};
  test_support::Child receiver = test_support::spawn([&] {
    Commpass receiver_node =
        Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13551});
    [[maybe_unused]] const auto silence = receiver_node.create_state<Silence>();
    receiver_node.timeout_kernel<Probe>(5s, meta::Condition("{} == 3", &Probe::first_field),
                                        {U("{} = {} + 1", &Silence::expiries, &Silence::expiries)},
                                        {U("{} = 2", &Probe::first_field)}, meta::ReceiveAction::RETX);

    bool quit = false;
    receiver_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                                [&](net::Position, Quit &) { quit = true; });

    const auto give_up = std::chrono::steady_clock::now() + 25s;
    while (!quit && std::chrono::steady_clock::now() < give_up) {
      (void) receiver_node.step(100ms);
    }
    return quit ? 0 : 4;
  });

  Commpass sender_node = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13552});
  const net::Position r_position = sender_node.cluster().position("r");
  std::optional<Probe> echo;
  net::Position echo_from;
  sender_node.receive<Probe>(std::true_type{}, [&](net::Position from, Probe &echoed) {
    echo = echoed;
    echo_from = from;
  });

  // The receiver compiles and attaches its program after init. A probe is sent every 300 ms until the echo
  // arrives, for 15 s at most.
  const auto give_up = std::chrono::steady_clock::now() + 15s;
  while (!echo.has_value() && std::chrono::steady_clock::now() < give_up) {
    Probe probe{3, 10};
    sender_node.backend().send(r_position, probe);
    (void) sender_node.step(300ms);
  }

  EXPECT_TRUE(echo.has_value()) << "the kernel echo of the timeout routine never reached the sender's UDP socket";
  if (echo.has_value()) {
    EXPECT_EQ(echo->first_field, 2) << "the packet update ran in the kernel before the echo";
    EXPECT_EQ(echo->second_field, 10);
    EXPECT_EQ(echo_from, r_position) << "the echo names the echoing node as its sender";
  }

  say_quit(sender_node, "r");
  EXPECT_EQ(test_support::wait_exit(receiver, 30s), 0) << test_support::drain(receiver);
}
