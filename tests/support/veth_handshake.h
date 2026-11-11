#pragma once

// A veth pair for a test, and the handshake that puts its far end into a forked child's own network namespace. The
// pair is `cpv0` and `cpv1` (`VethPair`): the parent keeps `cpv0` as 10.77.0.1 and the child gets `cpv1` as
// 10.77.0.2. Two pipes order the steps. The child says on `unshared` that it has its namespace. The parent moves
// `cpv1` into it, addresses `cpv0` and says so on `ready`. The child then addresses `cpv1`.
#include "shell.h"
#include "two_process.h"

#include <gtest/gtest.h>
#include <sched.h>
#include <string>
#include <unistd.h>

namespace test_support {

/** The veth pair `cpv0` and `cpv1`, created when built and deleted when destroyed. `created` says whether `ip` made
 * it: a test without the privilege skips. */
struct VethPair {
  bool created{false};

  VethPair() { created = shell("ip link add cpv0 type veth peer name cpv1 >/dev/null 2>&1") == 0; }

  ~VethPair() {
    if (created) {
      shell("ip link del cpv0 >/dev/null 2>&1");
    }
  }

  VethPair(const VethPair &) = delete;
  VethPair &operator=(const VethPair &) = delete;
};

/**
 * The child's half of the handshake. Returns 0 once `cpv1` is up in the child's own namespace, or the exit code of
 * the step that failed. The codes are 5 for the namespace, 6 for the byte to the parent, 7 for the parent's byte and
 * 8 for `ip`.
 */
inline int take_far_end(const Pipe &unshared, const Pipe &ready) {
  if (unshare(CLONE_NEWNET) != 0) {
    return 5;
  }
  if (write(unshared.write_end, "u", 1) != 1) {
    return 6;
  }

  char byte = 0;
  if (read(ready.read_end, &byte, 1) != 1) {
    return 7;
  }
  if (shell("ip link set lo up && ip addr add 10.77.0.2/24 dev cpv1 && ip link set cpv1 up") != 0) {
    return 8;
  }
  return 0;
}

/**
 * The parent's half of the handshake, for the `child` that runs `take_far_end`. Every step is asserted, so a test
 * calls it through `ASSERT_NO_FATAL_FAILURE`.
 */
inline void give_far_end(const Pipe &unshared, const Pipe &ready, const Child &child) {
  char byte = 0;
  ASSERT_EQ(read(unshared.read_end, &byte, 1), 1);
  ASSERT_EQ(shell("ip link set cpv1 netns " + std::to_string(child.pid)), 0);
  ASSERT_EQ(shell("ip addr add 10.77.0.1/24 dev cpv0 && ip link set cpv0 up"), 0);
  ASSERT_EQ(write(ready.write_end, "g", 1), 1);
}

}  // namespace test_support
