#include "two_process.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <gtest/gtest.h>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;

// The fork helper the two-instance tests rely on (tests/support/two_process.h).
TEST(TwoProcess, ExitCodeAndWhatComeBack) {
  auto returned = test_support::spawn([] { return 7; });
  EXPECT_EQ(test_support::wait_exit(returned, 5s), 7);
  EXPECT_EQ(test_support::drain(returned), "");

  auto threw = test_support::spawn([] -> int { throw std::runtime_error("boom"); });
  EXPECT_EQ(test_support::wait_exit(threw, 5s), 3);
  EXPECT_EQ(test_support::drain(threw), "child threw: boom\n");
}

TEST(TwoProcess, AnInvalidChildIsRefusedNotWaitedOn) {
  // A failed fork must never reach waitpid(-1) (which would adopt any child and
  // report a false pass) nor kill(-1, SIGKILL) (every process, as root).
  test_support::Child none{-1, -1};
  EXPECT_THROW(test_support::wait_exit(none, 1s), std::invalid_argument);
  EXPECT_THROW(test_support::drain(none), std::invalid_argument);
}

// A test that leaves its body early (an exception from the library, a fatal assertion) must not leave its child
// running. A replica with no bound would live for ever and hold ctest's pipe open for the whole timeout of the
// test. The handle kills and reaps a child still running when it goes. A child already reaped is left alone: its
// pid may be another process by then.
TEST(TwoProcess, AChildStillRunningWhenItsHandleGoesIsKilledAndReaped) {
  pid_t pid = -1;
  {
    const auto forever = test_support::spawn([] {
      for (;;) {
        std::this_thread::sleep_for(1s);
      }
      return 0;
    });
    pid = forever.pid;
    ASSERT_GT(pid, 0);
    EXPECT_EQ(::kill(pid, 0), 0) << "alive while held";
  }

  EXPECT_EQ(::kill(pid, 0), -1) << "killed and reaped when the handle went";
  EXPECT_EQ(errno, ESRCH);
}

TEST(TwoProcess, AChildAlreadyWaitedForIsNotTouchedAgain) {
  auto done = test_support::spawn([] { return 0; });
  EXPECT_EQ(test_support::wait_exit(done, 5s), 0);
  EXPECT_EQ(done.pid, -1) << "reaped: the handle forgets the pid, so its going signals nobody";
  EXPECT_EQ(test_support::drain(done), "") << "the pipe is read after the wait, as every test does";
}
