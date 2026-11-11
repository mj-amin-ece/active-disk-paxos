// The readiness handshake of the demos: a receiver announces itself while it is not done, a sender sends only once
// it has heard the receiver. Two UDP instances in one process over the loopback.
#include "commpass.h"
#include "privilege.h"
#include "ready.h"

#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <thread>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Payload {
  std::uint32_t value;
};
}  // namespace

TEST(Ready, TheSenderWaitsForTheReceiversAnnounceAndTheReceiverStopsWhenDone) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"receiver", "127.0.0.1:13640"}, {"sender", "127.0.0.1:13641"}};
  std::optional<Commpass> sender;
  std::thread second([&] {
    sender.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13641}));
  });
  Commpass receiver = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13640});
  second.join();
  ASSERT_TRUE(sender.has_value());

  bool got = false;
  receiver.receive<Payload>(std::true_type{}, [&](net::Position, Payload &payload) { got = payload.value == 7; });

  // The sender's thread hears the receiver, then sends once.
  std::thread sending([&] {
    const bool heard = examples::ready::await(*sender, sender->cluster().position("receiver"), 5000ms);
    if (!heard) {
      return;
    }
    Payload payload{7};
    (void) sender->backend().send(sender->cluster().position("receiver"), payload);
  });

  // The receiver announces while the payload has not landed. Neither side relies on a fixed sleep.
  const std::array senders{receiver.cluster().position("sender")};
  const auto started = std::chrono::steady_clock::now();
  EXPECT_TRUE(examples::ready::announce_until(
      receiver, senders, [&] { return got; }, 5000ms))
      << "the payload never landed: the handshake did not complete";
  EXPECT_LT(std::chrono::steady_clock::now() - started, 2000ms) << "the handshake took longer than a few announces";

  sending.join();
  EXPECT_TRUE(got);
}

TEST(Ready, AnAnnounceNobodyAnswersEndsAtTheBudget) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"receiver", "127.0.0.1:13642"}, {"sender", "127.0.0.1:13643"}};
  std::optional<Commpass> sender;
  std::thread second([&] {
    sender.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13643}));
  });
  Commpass receiver = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13642});
  second.join();

  // The sender that hears no Ready (the receiver has not announced yet) gives up at its budget.
  const auto started = std::chrono::steady_clock::now();
  EXPECT_FALSE(examples::ready::await(*sender, sender->cluster().position("receiver"), 200ms));
  EXPECT_GE(std::chrono::steady_clock::now() - started, 200ms);

  // The receiver whose condition never holds gives up at its budget too. Its announces reach the sender's socket,
  // which nobody polls any more.
  const std::array senders{receiver.cluster().position("sender")};
  const auto announce_started = std::chrono::steady_clock::now();
  EXPECT_FALSE(examples::ready::announce_until(receiver, senders, [] { return false; }, 300ms));
  const auto took = std::chrono::steady_clock::now() - announce_started;
  EXPECT_GE(took, 300ms);
  EXPECT_LT(took, 1500ms);
}
