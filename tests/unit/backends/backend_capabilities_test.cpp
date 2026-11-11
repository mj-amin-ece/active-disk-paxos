#include "backends/afxdp/backend.h"
#include "backends/backend.h"
#include "backends/multicast.h"
#include "backends/one_sided.h"
#include "backends/rdma/backend.h"
#include "backends/remote_memory.h"
#include "backends/udp/backend.h"
#include "commpass.h"
#include "net/header/frame_header.h"
#include "privilege.h"
#include "utils/error.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace commpass;

// A concrete backend that declares the `multicast()` accessor must keep the
// `multicast(packet)` and `multicast<T>(data)` conveniences of the base
// visible. A declaration of the name hides every base overload without a
// using-declaration. So a program holding the concrete type loses nothing the
// base offers.
template<typename Candidate>
concept KeepsTheMulticastConveniences =
    requires(Candidate &backend, std::uint64_t value, net::Packet<mem::ViewBuffer> &packet) {
      { backend.multicast(value) } -> std::same_as<bool>;
      { backend.multicast(packet) } -> std::same_as<bool>;
      { backend.multicast() } -> std::same_as<backends::Multicast *>;
    };
static_assert(KeepsTheMulticastConveniences<backends::udp::Backend>);
static_assert(KeepsTheMulticastConveniences<backends::rdma::Backend>);
static_assert(KeepsTheMulticastConveniences<backends::afxdp::Backend>);

namespace {
// The smallest concrete Backend: the transport alone, so every accessor below
// is the base's default. That is what a backend without a plane inherits (the
// capabilities are objects).
class TransportOnly : public backends::Backend {
 public:
  int broadcasts{0};

  TransportOnly() : backends::Backend(net::Position{0}, 2) {}

  net::Packet<mem::ViewBuffer> create_packet(std::size_t length) override { return make(length); }

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t length) override {
    return make(length);
  }

  bool transmit(net::Position /*peer*/, net::Packet<mem::ViewBuffer> & /*packet*/) override { return true; }

  bool transmit_broadcast(net::Packet<mem::ViewBuffer> & /*packet*/) override {
    ++broadcasts;
    return true;
  }

  std::size_t poll(std::size_t /*max*/, backends::FrameSink & /*sink*/) override { return 0; }

  [[nodiscard]] int readiness_fd() const noexcept override { return -1; }

  // The owner's side of a taken frame.
  std::vector<std::size_t> released;

  net::Frame<> deliver_for_test(net::Position sender, net::Packet<mem::ViewBuffer> &packet, std::size_t slot) {
    return frame_for(sender, packet, slot);
  }

  using backends::Backend::consumed;

 protected:
  void release_slot(std::size_t slot) noexcept override { released.push_back(slot); }

 private:
  std::array<std::uint8_t, 256> m_scratch{};

  net::Packet<mem::ViewBuffer> make(std::size_t length) {
    net::Packet<mem::ViewBuffer> packet(mem::ViewBuffer(m_scratch.data(), net::FrameHeader::size + length),
                                        net::FrameHeader::size);
    net::frame_header(packet) = net::FrameHeader{};
    return packet;
  }
};

// The transport with a multicast object: the convenience goes through it.
class WithGroup : public TransportOnly, public backends::Multicast {
 public:
  int group_sends{0};
  using TransportOnly::transmit;  // the transport's overload stays visible beside the group's

  [[nodiscard]] backends::Multicast *multicast() noexcept override { return this; }

  bool transmit(net::Packet<mem::ViewBuffer> & /*packet*/) override {
    ++group_sends;
    return true;
  }

  [[nodiscard]] bool is_group() const noexcept override { return true; }
};
}  // namespace

// A backend without a plane returns null from every accessor, and nothing throws "not supported" by default. The
// multicast convenience falls to the broadcast.
TEST(BackendCapabilities, ABackendWithoutAPlaneAnswersNull) {
  TransportOnly backend;
  backends::Backend &base = backend;
  EXPECT_EQ(base.multicast(), nullptr);
  EXPECT_EQ(base.remote_memory(), nullptr);
  EXPECT_EQ(base.one_sided(), nullptr);
  EXPECT_EQ(base.offload(), nullptr) << "no kernel-side seam by default";

  std::uint64_t value = 7;
  EXPECT_TRUE(base.multicast(value));
  EXPECT_EQ(backend.broadcasts, 1) << "no object: the broadcast";
}

TEST(BackendCapabilities, AMulticastObjectIsUsedBeforeTheBroadcastFallback) {
  WithGroup backend;
  backends::Backend &base = backend;
  ASSERT_NE(base.multicast(), nullptr);
  EXPECT_TRUE(base.multicast()->is_group());

  std::uint64_t value = 7;
  EXPECT_TRUE(base.multicast(value));
  EXPECT_EQ(backend.group_sends, 1);
  EXPECT_EQ(backend.broadcasts, 0) << "the object took it";
}

// The facade's accessors throw `ConfigError` (`plane-unsupported`) when the object is null, and the message names
// the capability and the backend. So a program never tests a pointer. The test runs two UDP instances on two ports
// of the loopback, where the unicast loop is a multicast object that is not a group.
TEST(BackendCapabilities, TheFacadeNamesTheMissingPlane) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList peers{{"a", "127.0.0.1:13660"}, {"b", "127.0.0.1:13661"}};
  std::optional<Commpass> second_node;
  std::thread second([&] {
    second_node.emplace(Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13661}));
  });
  Commpass first_node = Commpass::init("lo", peers, Commpass::Options{.backend = backends::Kind::UDP, .port = 13660});
  second.join();
  ASSERT_TRUE(second_node.has_value());

  try {
    (void) first_node.remote_memory();
    FAIL() << "UDP has no remote memory";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PLANE_UNSUPPORTED);
    const std::string what = error.what();
    EXPECT_NE(what.find("UDP"), std::string::npos) << what;
    EXPECT_NE(what.find("remote memory"), std::string::npos) << what;
  }

  try {
    (void) first_node.one_sided();
    FAIL() << "UDP has no one-sided plane";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PLANE_UNSUPPORTED);
    EXPECT_NE(std::string(error.what()).find("one-sided"), std::string::npos) << error.what();
  }

  ASSERT_NE(first_node.backend().multicast(), nullptr) << "two ports: the unicast loop is a multicast object";
  EXPECT_FALSE(first_node.backend().multicast()->is_group());
}

// The backend is the slot's owner. A release on the thread that delivered the
// frame reaches the backend's pool. One from another thread is counted and not
// honoured. The slots a program holds are counted while held.
TEST(SlotOwner, AReleaseOnTheDeliveringThreadReachesTheBackend) {
  TransportOnly backend;
  auto packet = backend.create_packet(8);
  net::Frame<> frame = backend.deliver_for_test(net::Position{1}, packet, 3);
  EXPECT_TRUE(frame.takable());

  {
    const net::Held held = frame.take();
    EXPECT_TRUE(backend.consumed(frame)) << "the backend reads the taken flag after the callback";
    EXPECT_EQ(backend.held_slots(), 1U);
  }

  EXPECT_EQ(backend.released, (std::vector<std::size_t>{3}));
  EXPECT_EQ(backend.held_slots(), 0U);
  EXPECT_EQ(backend.stats().leaked_releases, 0U);
}

TEST(Held, ADestroyOffTheLoopThreadIsCountedNotReleased) {
  TransportOnly backend;
  auto packet = backend.create_packet(8);
  net::Frame<> frame = backend.deliver_for_test(net::Position{1}, packet, 5);

  std::optional<net::Held> held = frame.take();
  (void) backend.consumed(frame);
  std::thread([&] { held.reset(); }).join();

  EXPECT_TRUE(backend.released.empty()) << "a release from another thread reached the pool";
  EXPECT_EQ(backend.stats().leaked_releases, 1U);
  EXPECT_EQ(backend.held_slots(), 1U) << "the slot stays held: nothing released it";
}

TEST(SlotOwner, AFrameNotTakenIsNotCounted) {
  TransportOnly backend;
  auto packet = backend.create_packet(8);
  const net::Frame<> frame = backend.deliver_for_test(net::Position{1}, packet, 9);
  EXPECT_FALSE(backend.consumed(frame));
  EXPECT_EQ(backend.held_slots(), 0U);
  EXPECT_TRUE(backend.released.empty());
}

// A `Held` that outlives its backend must not reach the dead owner. Such is a
// protocol's vector of frames declared before the instance and destroyed after
// it. The `Held` knows the owner is gone (`owner_alive()` false) and releases
// nothing. The backend's destructor logs how many slots were still held.
TEST(Held, AHeldOutlivingItsBackendReleasesNothing) {
  std::optional<TransportOnly> backend;
  backend.emplace();
  auto packet = backend->create_packet(8);
  net::Frame<> frame = backend->deliver_for_test(net::Position{1}, packet, 6);

  {
    const net::Held held = frame.take();
    EXPECT_TRUE(backend->consumed(frame));
    EXPECT_TRUE(held.owner_alive());
    EXPECT_EQ(backend->held_slots(), 1U) << "what the destructor's line will say";
    backend.reset();  // the backend dies first
    EXPECT_FALSE(held.owner_alive());
  }  // the Held dies after it: no owner to reach, nothing released, nothing dereferenced
}

// A frame taken and dropped inside the same callback: the release comes before
// the backend's `consumed`, and the held count must still end at zero.
TEST(SlotOwner, AFrameTakenAndDroppedInItsCallbackHoldsNothing) {
  TransportOnly backend;
  auto packet = backend.create_packet(8);
  net::Frame<> frame = backend.deliver_for_test(net::Position{1}, packet, 2);

  {
    const net::Held held = frame.take();
  }

  EXPECT_TRUE(backend.consumed(frame));
  EXPECT_EQ(backend.released, (std::vector<std::size_t>{2}));
  EXPECT_EQ(backend.held_slots(), 0U);
}
