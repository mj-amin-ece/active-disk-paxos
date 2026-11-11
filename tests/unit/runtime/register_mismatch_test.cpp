#include "commpass.h"
#include "privilege.h"
#include "runtime/registers/message.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
const Commpass::RemoteNodesList PEERS{{"a", "127.0.0.1:13511"}, {"b", "127.0.0.1:13512"}};

Commpass node(std::uint16_t port) {
  return Commpass::init("lo", PEERS, Commpass::Options{.backend = backends::Kind::UDP, .port = port});
}

struct Quit {
  std::uint64_t magic;
};

constexpr std::uint64_t QUIT = 0x5155495421212121ULL;

/** The replica that holds "shared" as four bytes and serves until the quit. */
int four_byte_replica() {
  Commpass replica = node(13512);
  [[maybe_unused]] const auto reg = replica.create_register<std::uint32_t>("shared");
  replica.receive<Quit>([](net::Position, const Quit &quit) { return quit.magic == QUIT; },
                        [&replica](net::Position, Quit &) { replica.stop(); });
  replica.run();
  return 0;
}

/** A name whose 16-bit id collides with the id of `name`, found by search. */
std::string colliding_name(const std::string &name) {
  const std::uint16_t target = registers::register_id(name);
  for (unsigned i = 0; i < 1'000'000; ++i) {
    const std::string candidate = "r" + std::to_string(i);
    if (candidate != name && registers::register_id(candidate) == target) {
      return candidate;
    }
  }
  return {};
}
}  // namespace

// A replica that holds a register of another size under the same id answers an ERROR. The client's batch throws
// `ConfigError` (`register-mismatch`) at its first round instead of silently pairing two different registers.
TEST(RegisterMismatch, AReplicaWithAnotherSizeFailsTheBatchByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  test_support::Child replica = test_support::spawn(four_byte_replica);
  Commpass client = node(13511);
  auto reg = client.create_register<std::uint64_t>("shared");  // eight bytes here
  const std::size_t other = 1 - reg.self();
  std::this_thread::sleep_for(300ms);  // the replica's loop is up

  try {
    (void) reg.write(other, 42, 500ms);
    FAIL() << "a size mismatch must fail the batch by code";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::REGISTER_MISMATCH);
  }

  Quit quit{QUIT};
  client.backend().send(client.cluster().position("b"), quit);
  EXPECT_EQ(test_support::wait_exit(replica, 10s), 0) << test_support::drain(replica);
}

TEST(RegisterCollision, TwoNamesWithOneHashAreRefusedAtCreate) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass single = Commpass::init("lo");  // one replica: self
  (void) single.create_register<std::uint64_t>("alpha");
  const std::string other = colliding_name("alpha");
  ASSERT_FALSE(other.empty());

  try {
    (void) single.create_register<std::uint64_t>(other);
    FAIL() << "two names with one id must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::REGISTER_TAG_COLLISION);
  }
}
