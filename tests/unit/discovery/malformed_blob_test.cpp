#include "discovery/bootstrap.h"
#include "privilege.h"
#include "system/cluster.h"
#include "system/record.h"
#include "utils/error.h"

#include <chrono>
#include <cstdint>
#include <exception>
#include <gtest/gtest.h>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
constexpr std::uint32_t TEST_KIND = 0x7E57B10BU;  // a kind id no backend has

/** A hook whose blob is three bytes and whose parser accepts five: every record it reads is refused. */
system::CapabilityHook refusing_hook() {
  return {.kind = TEST_KIND,
          .name = "test",
          .supported = [](const system::System &) { return true; },
          .write = [](const system::LocalSystem &) { return std::vector<std::uint8_t>{1, 2, 3}; },
          .parse =
              [](system::RemoteSystem &, std::span<const std::uint8_t> bytes) {
                if (bytes.size() != 5) {
                  throw ConfigError(ErrorCode::PEER_RECORD, "test blob: expected 5 bytes");
                }
              }};
}

std::vector<system::Peer> list_of(std::uint16_t self_port, std::uint16_t other_port, const std::string &self_name,
                                  const std::string &other_name) {
  return {{.name = self_name, .endpoint = {net::IpAddress("127.0.0.1"), self_port}, .is_self = true},
          {.name = other_name, .endpoint = {net::IpAddress("127.0.0.1"), other_port}, .is_self = false}};
}

/** Runs discovery on `cluster` with the refusing hook. Returns the code of the error that ended it, or "none". */
std::string discover_outcome(system::Cluster &cluster, std::span<const system::Peer> peers) {
  const system::CapabilityHook hook = refusing_hook();

  try {
    discovery::discover(cluster, peers, 2000ms, std::span<const system::CapabilityHook>(&hook, 1));
    return "none";
  } catch (const Error &error) {
    return std::string(to_string(error.code()));
  } catch (const std::exception &error) {
    return std::string("other: ") + error.what();
  }
}
}  // namespace

// A capability blob a hook refuses leaves its peer pending, as the record's contract says: a corrected record still
// lands on a later datagram. It does not end discovery with the hook's own error. Here both nodes refuse each
// other's blob, so both wait for the deadline and name the peer still missing.
TEST(MalformedBlob, ARefusedBlobLeavesThePeerPendingUntilTheDeadline) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster_a(std::string("lo"));
  system::Cluster cluster_b(std::string("lo"));
  cluster_a.local().set_name("a").set_port(13541);
  cluster_b.local().set_name("b").set_port(13542);
  const std::vector<system::Peer> list_a = list_of(13541, 13542, "a", "b");
  const std::vector<system::Peer> list_b = list_of(13542, 13541, "b", "a");
  cluster_a.assign_positions(list_a);
  cluster_b.assign_positions(list_b);

  std::string outcome_b;
  std::thread side_b([&] { outcome_b = discover_outcome(cluster_b, list_b); });
  const std::string outcome_a = discover_outcome(cluster_a, list_a);
  side_b.join();

  EXPECT_EQ(outcome_a, "peer-unreachable") << "a refused blob is a pending peer, not the end of discovery";
  EXPECT_EQ(outcome_b, "peer-unreachable");
  EXPECT_TRUE(cluster_a.remotes().empty()) << "nothing was added for a peer whose record was refused";
}
