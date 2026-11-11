#include "commpass.h"
#include "privilege.h"
#include "two_process.h"
#include "utils/error.h"

#include <chrono>
#include <exception>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

// Two nodes with different peer lists refuse each other at discovery: each `init` throws `ConfigError`
// (`peer-list-mismatch`) instead of running with disagreeing tables. The child lists a third peer the parent does
// not, so its self-position differs from the position the parent's list gives its endpoint. The parent's record,
// numbering itself 0, lands at 1 in the child's list. Both sides refuse.
TEST(PeerListMismatch, APeerWithAnotherListIsRefusedByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList ours{{"a", "127.0.0.1:13521"}, {"b", "127.0.0.1:13522"}};
  const Commpass::RemoteNodesList theirs{{"z", "127.0.0.1:13000"}, {"a", "127.0.0.1:13521"}, {"b", "127.0.0.1:13522"}};

  auto child = test_support::spawn([&] {
    try {
      const Commpass node_b = Commpass::init(
          "lo", theirs, Commpass::Options{.backend = backends::Kind::UDP, .port = 13522, .bootstrap_timeout = 3000ms});
    } catch (const ConfigError &e) {
      return e.code() == ErrorCode::PEER_LIST_MISMATCH ? 0 : 5;
    } catch (const std::exception &) {
      return 6;  // its discovery timed out waiting for z: the refusal must come first
    }
    return 7;
  });

  try {
    const Commpass node_a = Commpass::init(
        "lo", ours, Commpass::Options{.backend = backends::Kind::UDP, .port = 13521, .bootstrap_timeout = 3000ms});
    FAIL() << "a peer whose record names another position for itself must be refused";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::PEER_LIST_MISMATCH);
    EXPECT_NE(std::string(e.what()).find('b'), std::string::npos) << e.what();
  }

  EXPECT_EQ(test_support::wait_exit(child, 15s), 0) << test_support::drain(child);
}
