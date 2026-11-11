#include "backends/rdma/backend.h"
#include "backends/rdma/multicast.h"
#include "commpass.h"
#include "mem/arena_geometry.h"
#include "meta/payload_tag.h"
#include "system/nic/network_interface.h"
#include "two_process.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Beat {
  std::uint64_t number;
};

constexpr std::size_t GROUP_SLOTS = backends::rdma::MulticastChannel::receive_slots_of(
    mem::ArenaGeometry{});                                  // both processes run the default geometry
constexpr int FRAMES = static_cast<int>(GROUP_SLOTS) + 36;  // past the group queue pair's receive slots
constexpr int SKIP = 77;

bool hardware_group(Commpass &instance) {
  const auto *rdma = dynamic_cast<backends::rdma::Backend *>(&instance.backend());
  return rdma != nullptr && rdma->multicast_status().starts_with("hardware group");
}
}  // namespace

// A frame received through the multicast group and re-sent (an ack, an echo) goes out as a RETX. The completion
// of that RETX must give the receive slot back to the group, not to the UC queue. Otherwise, after as many
// re-sends as the group queue pair has receive slots, the group receives nothing more. Here every group frame is
// echoed, more times than there are slots, and every one must still arrive.
TEST(MulticastRetx, AnEchoedGroupFrameGivesItsSlotBackToTheGroup) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "RDMA and the multicast group need root";
  }
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr) {
    GTEST_SKIP() << "set COMMPASS_TEST_IFACE to an RDMA-capable interface";
  }
  const std::string iface = iface_env;
  if (!system::NetworkInterface(iface).is_rdma_supported()) {
    GTEST_SKIP() << "no RDMA device on " << iface;
  }

  const std::string address = system::NetworkInterface(iface).default_ip().to_string();
  const Commpass::RemoteNodesList peers{{"a", address + ":13493"}, {"b", address + ":13494"}};
  const auto init = [&](std::uint16_t port) {
    return Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = port});
  };

  test_support::Child echoer = test_support::spawn([&] {
    Commpass node_b = init(13494);
    if (!hardware_group(node_b)) {
      return SKIP;
    }

    int echoed = 0;
    // The echo is an ack routine: the received frame itself goes back to its sender (the RETX of a
    // group-received slot).
    node_b.ack<Beat>(std::true_type{}, [&](net::Position, Beat &) { ++echoed; });

    while (echoed < FRAMES) {
      const int before = echoed;
      const auto give_up = std::chrono::steady_clock::now() + 10000ms;
      while (echoed == before && std::chrono::steady_clock::now() < give_up) {
        (void) node_b.step(10000ms);
      }
      if (echoed == before) {
        return 2;  // nothing for 10 s
      }
    }
    return 0;
  });

  Commpass node_a = init(13493);
  if (!hardware_group(node_a)) {
    (void) test_support::wait_exit(echoer, 30s);
    GTEST_SKIP() << "no hardware multicast group on " << iface;
  }

  int answered = 0;
  std::uint64_t current = 0;
  bool echoed = false;
  node_a.receive<Beat>(std::true_type{}, [&](net::Position, Beat &beat) { echoed = echoed || beat.number == current; });

  for (std::uint64_t number = 0; number < static_cast<std::uint64_t>(FRAMES); ++number) {
    current = number;
    echoed = false;
    const auto give_up = std::chrono::steady_clock::now() + 3s;
    while (!echoed && std::chrono::steady_clock::now() < give_up) {
      Beat beat{number};
      node_a.backend().multicast(beat);
      (void) node_a.step(200ms);
    }
    if (!echoed) {
      break;
    }
    answered = static_cast<int>(number) + 1;
  }

  const int code = test_support::wait_exit(echoer, 30s);
  if (code == SKIP) {
    GTEST_SKIP() << "no hardware multicast group on " << iface << " (the echoer's side)";
  }
  if (answered == 0) {
    GTEST_SKIP() << "the group does not loop back between two processes on this host";
  }

  EXPECT_EQ(answered, FRAMES) << "the echoes stopped after " << answered << " group frames (the group queue pair holds "
                              << GROUP_SLOTS << " receive slots)";
  EXPECT_EQ(code, 0) << test_support::drain(echoer);
}
