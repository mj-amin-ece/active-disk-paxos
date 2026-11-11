#include "commpass.h"
#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/payload_tag.h"
#include "meta/update.h"
#include "net/frame.h"
#include "net/header/frame_header.h"
#include "two_process.h"

#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <optional>
#include <sys/socket.h>
#include <sys/time.h>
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

constexpr std::uint64_t QUIT = 0x5155495421212122ULL;

struct Seen : public commpass::State {
  int count{};
  Seen() = default;
};
}  // namespace

// The kernel-side echo must carry a valid IPv4 header checksum. With the checksum zeroed, an XDP_TX echo is
// dropped at the IP layer of every Linux UDP receiver. Only an AF_XDP receiver, which skips that check, ever sees
// one. Here the receiver answers in the kernel and the sender is a UDP socket on another port of the same host.
// The echo must arrive, with the update applied and the echoing node as its sender.
TEST(AckKernelUdp, TheKernelEchoReachesAUdpReceiverOnAnotherPort) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13531"}, {"s", "127.0.0.1:13532"}};
  test_support::Child receiver = test_support::spawn([&] {
    Commpass receiver_node =
        Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13531});
    [[maybe_unused]] const auto seen = receiver_node.create_state<Seen>();
    receiver_node.ack_kernel<Probe>(meta::Condition("{} == 3", &Probe::first_field),
                                    {U("{} = 2", &Probe::first_field), U("{} = 1", &Seen::count)});

    // The kernel answers. This process only has to stay alive until the sender says stop. A Quit is another type,
    // so it passes to user space, to a routine of the loop.
    bool quit = false;
    receiver_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                                [&](net::Position, Quit &) { quit = true; });

    const auto give_up = std::chrono::steady_clock::now() + 25s;
    while (!quit && std::chrono::steady_clock::now() < give_up) {
      (void) receiver_node.step(100ms);
    }
    return quit ? 0 : 4;
  });

  Commpass sender_node = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13532});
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

  EXPECT_TRUE(echo.has_value()) << "the kernel echo never reached the sender's UDP socket";
  if (echo.has_value()) {
    EXPECT_EQ(echo->first_field, 2) << "the update ran in the kernel before the echo";
    EXPECT_EQ(echo->second_field, 10);
    EXPECT_EQ(echo_from, r_position) << "the echo names the echoing node as its sender";
  }

  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {
    sender_node.backend().send(r_position, quit);
    std::this_thread::sleep_for(100ms);
  }

  EXPECT_EQ(test_support::wait_exit(receiver, 30s), 0) << test_support::drain(receiver);
}

// The receive program (and so the kernel-side ack) gates on the sender as the quorum program does. The position
// in the frame header must name a member whose endpoint is the frame's source. A stranger's frame with the right
// tag and a member's position, from a socket the peer list does not have, is passed to the stack. Nobody echoes
// it. A member's frame is echoed.
TEST(AckKernelUdp, AStrangersFrameWithTheRightTagIsNotEchoed) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "attaching XDP needs root";
  }

  const Commpass::RemoteNodesList peers{{"r", "127.0.0.1:13561"}, {"s", "127.0.0.1:13562"}};
  test_support::Child receiver = test_support::spawn([&] {
    Commpass receiver_node =
        Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13561});
    [[maybe_unused]] const auto seen = receiver_node.create_state<Seen>();
    receiver_node.ack_kernel<Probe>(meta::Condition("{} == 3", &Probe::first_field),
                                    {U("{} = 2", &Probe::first_field), U("{} = 1", &Seen::count)});

    bool quit = false;
    receiver_node.receive<Quit>([](net::Position, const Quit &quit_message) { return quit_message.magic == QUIT; },
                                [&](net::Position, Quit &) { quit = true; });

    const auto give_up = std::chrono::steady_clock::now() + 25s;
    while (!quit && std::chrono::steady_clock::now() < give_up) {
      (void) receiver_node.step(100ms);
    }
    return quit ? 0 : 4;
  });

  Commpass sender_node = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13562});
  const net::Position r_position = sender_node.cluster().position("r");
  const net::Position s_position = sender_node.cluster().self();

  // A member's probe is echoed, which shows the program is live. It is sent until the echo, 15 s at most.
  std::optional<Probe> echo;
  sender_node.receive<Probe>(std::true_type{}, [&](net::Position, Probe &echoed) { echo = echoed; });
  const auto give_up = std::chrono::steady_clock::now() + 15s;
  while (!echo.has_value() && std::chrono::steady_clock::now() < give_up) {
    Probe probe{3, 10};
    sender_node.backend().send(r_position, probe);
    (void) sender_node.step(300ms);
  }
  ASSERT_TRUE(echo.has_value()) << "the member's echo never arrived: the program is not live";

  // The stranger: a plain UDP socket on a port the peer list does not have, sending a well-formed frame that names
  // s's position as its sender.
  const int stranger = ::socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_GE(stranger, 0);
  sockaddr_in own_address{};
  own_address.sin_family = AF_INET;
  own_address.sin_port = htons(13563);
  own_address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::bind(stranger, reinterpret_cast<const sockaddr *>(&own_address), sizeof(own_address)), 0);
  const timeval wait{.tv_sec = 1, .tv_usec = 0};
  ASSERT_EQ(::setsockopt(stranger, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)), 0);

  // The frame it sends: a probe the condition accepts, under s's position.
  std::array<std::uint8_t, net::FrameHeader::size + sizeof(Probe)> wire{};
  net::FrameHeader header;
  header.set_tag(meta::tag_of<Probe>()).set_sender(s_position).set_length(sizeof(Probe));
  std::memcpy(wire.data(), &header, net::FrameHeader::size);
  const Probe forged{3, 10};
  std::memcpy(wire.data() + net::FrameHeader::size, &forged, sizeof(Probe));

  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_port = htons(13561);
  destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int echoes_to_the_stranger = 0;
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(::sendto(stranger, wire.data(), wire.size(), 0, reinterpret_cast<const sockaddr *>(&destination),
                       sizeof(destination)),
              static_cast<ssize_t>(wire.size()));
    std::array<std::uint8_t, 256> back{};
    if (::recv(stranger, back.data(), back.size(), 0) > 0) {
      ++echoes_to_the_stranger;
    }
  }

  ::close(stranger);
  EXPECT_EQ(echoes_to_the_stranger, 0)
      << "the kernel echoed a frame whose source is not the endpoint of the position it names";

  Quit quit{QUIT};
  for (int i = 0; i < 5; ++i) {
    sender_node.backend().send(r_position, quit);
    std::this_thread::sleep_for(100ms);
  }

  EXPECT_EQ(test_support::wait_exit(receiver, 30s), 0) << test_support::drain(receiver);
}
