// The arena's geometry over RDMA. A 4096-byte slot carries a 4000-byte payload over the unicast queue pairs. The
// HCA segments at the path MTU (Soft-RoCE and a ConnectX-4 both do). A peer whose geometry differs makes `init`
// throw `ConfigError` (`peer-record`), since every node's arena has the layout a one-sided write lands on. Two
// processes on the test interface's device.
#include "commpass.h"
#include "mem/arena_geometry.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <type_traits>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
const char *test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

std::string iface_ip(const char *name) {
  return system::NetworkInterface(std::string(name)).default_ip().to_string();
}

bool rdma_here() {
  return geteuid() == 0 && test_iface() != nullptr
      && system::NetworkInterface(std::string(test_iface())).is_rdma_supported();
}

/** 4000 bytes: a counter and a pattern derived from it. */
struct Big {
  std::uint64_t number;
  std::array<std::uint8_t, 3992> bytes;

  static Big of(std::uint64_t number) {
    Big big{};
    big.number = number;
    for (std::size_t i = 0; i < big.bytes.size(); ++i) {
      // The counter times 31 plus the index, kept to its low byte: the pattern differs per frame and per byte.
      big.bytes[i] = static_cast<std::uint8_t>(((number * 31) + i) & 0xFF);
    }
    return big;
  }
};

static_assert(sizeof(Big) == 4000);
constexpr std::uint64_t BIG_FRAMES = 8;
constexpr mem::ArenaGeometry LARGE{.slot_bytes = 4096};

int big_sender(const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass sender = Commpass::init(test_iface(), peers,
                                   Commpass::Options{.backend = backends::Kind::RDMA, .port = port, .arena = LARGE});

  std::this_thread::sleep_for(500ms);
  for (std::uint64_t number = 0; number < BIG_FRAMES; ++number) {
    Big big = Big::of(number);
    if (!sender.backend().send(sender.cluster().position("r"), big)) {
      return 2;
    }
    std::this_thread::sleep_for(5ms);
  }

  std::this_thread::sleep_for(500ms);
  return 0;
}
}  // namespace

TEST(RdmaLargeSlot, A4000BytePayloadCrossesUnicast) {
  if (!rdma_here()) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device on it";
  }

  const std::string address = iface_ip(test_iface());
  const Commpass::RemoteNodesList peers{{"r", address + ":13561"}, {"s", address + ":13562"}};
  auto child = test_support::spawn([&] { return big_sender(peers, 13562); });
  Commpass receiver = Commpass::init(test_iface(), peers,
                                     Commpass::Options{.backend = backends::Kind::RDMA, .port = 13561, .arena = LARGE});

  std::uint64_t received = 0;
  std::uint64_t intact = 0;
  receiver.receive<Big>(std::true_type{}, [&](net::Position, Big &big) {
    ++received;
    if (big.bytes == Big::of(big.number).bytes) {
      ++intact;
    }
  });

  const auto give_up = std::chrono::steady_clock::now() + 5s;
  while (received < BIG_FRAMES && std::chrono::steady_clock::now() < give_up) {
    (void) receiver.step(10ms);
  }

  EXPECT_EQ(received, BIG_FRAMES) << "4000-byte payloads lost over the unicast queue pairs";
  EXPECT_EQ(intact, received) << "a 4000-byte payload arrived changed";
  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}

// The peer's geometry is read from its record. A mismatch throws `ConfigError` (`peer-record`) before any queue
// pair is built, and the message names the peer and each field that differs.
TEST(RdmaGeometry, APeerWithAnotherGeometryIsRefusedByName) {
  if (!rdma_here()) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device on it";
  }

  const std::string address = iface_ip(test_iface());
  const Commpass::RemoteNodesList peers{{"r", address + ":13563"}, {"s", address + ":13564"}};
  auto child = test_support::spawn([&] {
    try {
      const Commpass sender =
          Commpass::init(test_iface(), peers,
                         Commpass::Options{.backend = backends::Kind::RDMA, .port = 13564});  // the default geometry
      return 3;  // accepted a peer with another geometry
    } catch (const ConfigError &error) {
      return error.code() == ErrorCode::PEER_RECORD ? 0 : 4;
    }
  });

  try {
    const Commpass receiver = Commpass::init(
        test_iface(), peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = 13563, .arena = LARGE});
    FAIL() << "a peer with another geometry was accepted";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PEER_RECORD);
    const std::string what = error.what();
    EXPECT_NE(what.find("slot_bytes 4096 here, 1500 there"), std::string::npos) << what;
    EXPECT_NE(what.find('s'), std::string::npos) << what;
  }

  EXPECT_EQ(test_support::wait_exit(child, 10s), 0) << test_support::drain(child);
}
