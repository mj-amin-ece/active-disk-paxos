#include "commpass.h"
#include "rdma_rig.h"
#include "runtime/registers/core.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <string>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
using Rig = test_support::RdmaRig;

const char *test_iface() {
  return test_support::rdma_test_iface();
}

/** The peer: the same two registers in the same order (the one-sided word index is creation order), then the plane
 * served until the Quit. */
int creating_peer(const std::string &iface, const Commpass::RemoteNodesList &peers, std::uint16_t port) {
  Commpass node_b = Commpass::init(iface, peers, Commpass::Options{.backend = backends::Kind::RDMA, .port = port});
  [[maybe_unused]] const auto word = node_b.create_register<std::uint64_t>("word");
  [[maybe_unused]] const auto wide = node_b.create_register<std::array<std::uint8_t, 16>>("wide");

  test_support::RdmaNoOpSink sink;
  const auto give_up = std::chrono::steady_clock::now() + 30s;
  while (!sink.quit && std::chrono::steady_clock::now() < give_up) {
    (void) node_b.backend().poll(8, sink);
  }
  return sink.quit ? 0 : 4;
}
}  // namespace

// On a backend with the one-sided plane and atomics on every replica, AUTO takes the one-sided plane for a word.
// For a value that is not a word it takes the message plane (the shape gate).
TEST(RegisterPlane, AutoTakesTheOneSidedPlaneWhenEveryGateHolds) {
  auto rig = Rig::make(13585, 13586, {}, creating_peer);
  if (!rig) {
    GTEST_SKIP() << "needs root, COMMPASS_TEST_IFACE and an RDMA device";
  }
  if (!rig->a.one_sided_supported()) {
    GTEST_SKIP() << "no one-sided atomics on " << test_iface();
  }

  const auto word = rig->a.create_register<std::uint64_t>("word");  // AUTO
  const auto wide = rig->a.create_register<std::array<std::uint8_t, 16>>("wide");
  EXPECT_EQ(word.plane(), registers::Plane::ONE_SIDED);
  EXPECT_EQ(wide.plane(), registers::Plane::MESSAGE) << "the shape gate: sixteen bytes are not a word";

  EXPECT_EQ(rig->finish(), 0);
}
