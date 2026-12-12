#include "backends/backend.h"
#include "frames.h"
#include "runtime/async/timer_handle.h"
#include "runtime/loop.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <fcntl.h>
#include <future>
#include <gtest/gtest.h>
#include <optional>
#include <stdexcept>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
// A backend the loop spins on (HIGH_THROUGHPUT, like RDMA) whose poll reports
// an event that is not a frame: a one-sided completion handed to a handler.
class EventOnlyBackend : public backends::Backend {
 public:
  int polls{0};
  int event_at{3};

  EventOnlyBackend() : backends::Backend(net::Position{0}, 2) {}

  net::Packet<mem::ViewBuffer> create_packet(std::size_t length) override { return make(length); }

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t length) override {
    return make(length);
  }

  bool transmit(net::Position /*peer*/, net::Packet<mem::ViewBuffer> & /*packet*/) override { return true; }

  bool transmit_broadcast(net::Packet<mem::ViewBuffer> & /*packet*/) override { return true; }

  std::size_t poll(std::size_t /*max*/, backends::FrameSink & /*sink*/) override { return ++polls == event_at ? 1 : 0; }

  void release_slot(std::size_t /*slot*/) noexcept override {}

  [[nodiscard]] int readiness_fd() const noexcept override { return -1; }

  [[nodiscard]] async::Policy idle_policy() const noexcept override { return async::Policy::HIGH_THROUGHPUT; }

 private:
  std::array<std::uint8_t, 256> m_scratch{};

  net::Packet<mem::ViewBuffer> make(std::size_t length) {
    return net::Packet<mem::ViewBuffer>(mem::ViewBuffer(m_scratch.data(), net::FrameHeader::size + length),
                                        net::FrameHeader::size);
  }
};
}  // namespace

// A backend the loop blocks on, by the base class's LOW_POWER idle policy. Its
// readiness descriptor is one end of a pipe; its poll delivers one frame-less
// event per byte written to the other end.
class PipeBackend : public backends::Backend {
 public:
  int polls{0};
  int fds[2]{-1, -1};

  PipeBackend() : backends::Backend(net::Position{0}, 2) {
    if (::pipe2(fds, O_NONBLOCK) != 0) {
      throw std::runtime_error("pipe");
    }
  }

  ~PipeBackend() override {
    ::close(fds[0]);
    ::close(fds[1]);
  }

  void arrive() const {
    const char byte = 'x';
    if (::write(fds[1], &byte, 1) != 1) {
      throw std::runtime_error("write");
    }
  }

  net::Packet<mem::ViewBuffer> create_packet(std::size_t length) override { return make(length); }

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t length) override {
    return make(length);
  }

  bool transmit(net::Position /*peer*/, net::Packet<mem::ViewBuffer> & /*packet*/) override { return true; }

  bool transmit_broadcast(net::Packet<mem::ViewBuffer> & /*packet*/) override { return true; }

  std::size_t poll(std::size_t /*max*/, backends::FrameSink & /*sink*/) override {
    ++polls;
    char byte = 0;
    return ::read(fds[0], &byte, 1) == 1 ? 1 : 0;
  }

  void release_slot(std::size_t /*slot*/) noexcept override {}

  [[nodiscard]] int readiness_fd() const noexcept override { return fds[0]; }

 private:
  std::array<std::uint8_t, 256> m_scratch{};

  net::Packet<mem::ViewBuffer> make(std::size_t length) {
    return net::Packet<mem::ViewBuffer>(mem::ViewBuffer(m_scratch.data(), net::FrameHeader::size + length),
                                        net::FrameHeader::size);
  }
};

struct Probe {
  std::uint64_t value;
};

// A backend that delivers real frames to the sink: one Probe per poll while
// `frames` is positive, so a routine of the table runs inside the poll.
class FrameBackend : public PipeBackend {
 public:
  int frames{0};
  std::array<std::uint8_t, 256> scratch{};

  std::size_t poll(std::size_t /*unused*/, backends::FrameSink &sink) override {
    ++polls;
    if (frames <= 0) {
      return 0;
    }
    --frames;
    auto frame = test_support::frame_of<Probe>(scratch, sizeof(Probe));
    sink(frame);
    return 1;
  }
};

// A routine the poll dispatches is a callback of the loop too, like a posted task and a timer body. A step from
// inside it throws `LogicError` (`reentrant-step`). The backend is never polled while a poll is still delivering: a
// nested poll would overwrite the receive slots the outer one is handing out.
TEST(Loop, StepInsideARoutineIsRefusedByCode) {
  FrameBackend backend;
  runtime::Loop loop{&backend};
  std::optional<ErrorCode> code;
  int ran = 0;
  loop.routines().register_receive<Probe>(std::true_type{}, [&](net::Position, Probe &) {
    ++ran;
    try {
      (void) loop.step(0ms);
    } catch (const LogicError &error) {
      code = error.code();
    }
  });

  backend.frames = 1;
  EXPECT_TRUE(loop.step(50ms));
  EXPECT_EQ(ran, 1);
  EXPECT_EQ(code, ErrorCode::REENTRANT_STEP);
  EXPECT_EQ(backend.polls, 1) << "the backend was polled again from inside its own delivery";
}

// A timer body is a callback as well (the posted-task case is StepInsideACallbackIsRefusedByCode).
TEST(Loop, StepInsideATimerBodyIsRefusedByCode) {
  runtime::Loop loop{nullptr};
  std::optional<ErrorCode> code;
  (void) loop.timeout(1ms, async::Policy::LOW_POWER, [&] {
    try {
      (void) loop.step(0ms);
    } catch (const LogicError &error) {
      code = error.code();
    }
    loop.stop();
  });

  loop.run();
  EXPECT_EQ(code, ErrorCode::REENTRANT_STEP);
}

// The loop's thread is the first thread that ran or stepped it, for the
// loop's life. A handle used from another thread between two steps of a
// step()-driven program posts its operation instead of applying it at once.
// Under a rule of "any thread while none is inside", that handle would race
// the next step on the timer's fields and the heap. This test runs under the
// tsan preset too.
TEST(Loop, AHandleUsedFromAnotherThreadBetweenStepsPostsItsOperation) {
  runtime::Loop loop{nullptr};
  int fired = 0;
  async::TimerHandle handle = loop.timeout(10s, async::Policy::LOW_POWER, [&] { ++fired; });
  (void) loop.step(0ms);  // this thread is the loop's from here on

  // Another thread re-arms the handle two hundred times while this thread keeps stepping.
  std::atomic<bool> arming{true};
  std::thread other([&] {
    for (int i = 0; i < 200; ++i) {
      handle.arm(5ms);  // between steps: posted, applied by the loop thread's next step
      std::this_thread::sleep_for(50us);
    }
    arming.store(false, std::memory_order_release);
  });
  while (arming.load(std::memory_order_acquire)) {
    (void) loop.step(1ms);
  }
  other.join();

  const auto start = std::chrono::steady_clock::now();
  while (fired == 0 && std::chrono::steady_clock::now() - start < 2s) {
    (void) loop.step(10ms);
  }
  EXPECT_EQ(fired, 1) << "the last arm (5 ms) was never applied";

  // The loop's thread is sticky: another thread may not step it afterwards either.
  std::optional<ErrorCode> code;
  std::thread intruder([&] {
    try {
      (void) loop.step(0ms);
    } catch (const LogicError &error) {
      code = error.code();
    }
  });
  intruder.join();
  EXPECT_EQ(code, ErrorCode::OFF_LOOP_THREAD);
}

// A backend whose polls are timestamped, for the wait's Balanced-timer path.
class TimedPipeBackend : public PipeBackend {
 public:
  std::vector<std::chrono::steady_clock::time_point> poll_times;

  std::size_t poll(std::size_t max, backends::FrameSink &sink) override {
    poll_times.push_back(std::chrono::steady_clock::now());
    return PipeBackend::poll(max, sink);
  }
};

// A BALANCED timer: the loop blocks for three quarters of the time to its
// deadline, then spins to it. That is the mode's definition, and the test
// pins the timing, not the enum alone.
TEST(Loop, ABalancedTimerBlocksThreeQuartersThenSpinsToItsDeadline) {
  TimedPipeBackend backend;
  runtime::Loop loop{&backend};
  int fired = 0;
  (void) loop.cron(40ms, async::Policy::BALANCED, [&] { ++fired; });
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED);

  const auto start = std::chrono::steady_clock::now();
  (void) loop.step(500ms);      // the probe, the block, the spin to the deadline
  EXPECT_TRUE(loop.step(0ms));  // the cron, due now
  EXPECT_EQ(fired, 1);

  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(elapsed, 38ms);
  EXPECT_LT(elapsed, 300ms);

  ASSERT_GE(backend.poll_times.size(), 3U) << "the loop did not spin before the deadline";
  EXPECT_GE(backend.poll_times[1] - start, 25ms) << "the loop spun before three quarters of the deadline had passed";
  EXPECT_LT(backend.poll_times[1] - start, 40ms)
      << "the loop blocked to the deadline instead of spinning the last quarter";
}

// A backend that declares BALANCED: the loop keeps polling for a grace after
// its last event before it blocks. Its descriptor never signals, so a
// frame that arrives inside the grace is seen by the spin alone.
class GraceBackend : public PipeBackend {
 public:
  int second_event_at{0};  // the poll number that delivers again; 0 for never

  std::size_t poll(std::size_t /*unused*/, backends::FrameSink & /*unused*/) override {
    ++polls;
    return polls == 1 || polls == second_event_at ? 1 : 0;
  }

  [[nodiscard]] async::Policy idle_policy() const noexcept override { return async::Policy::BALANCED; }
};

// A replica that sleeps between the messages of a request-reply exchange pays a wake-up per message. A BALANCED
// backend (UDP) keeps the loop polling for the grace after an event, Loop::DEFAULT_GRACE unless set. A poll then
// catches the next message of the exchange, not a wake. With nothing more coming, the loop blocks as it does for a
// LOW_POWER backend.
TEST(Loop, ABalancedBackendKeepsPollingForAGraceAfterAnEvent) {
  GraceBackend backend;
  backend.second_event_at = 40;
  runtime::Loop loop{&backend};
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED);

  EXPECT_TRUE(loop.step(500ms));  // the first event
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(loop.step(500ms)) << "the second event, inside the grace, was not polled for";
  EXPECT_LT(std::chrono::steady_clock::now() - start, 100ms) << "the loop blocked instead of polling through the grace";
  EXPECT_EQ(backend.polls, 40);

  backend.second_event_at = 0;
  const auto idle_start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(50ms));
  const auto idle = std::chrono::steady_clock::now() - idle_start;
  EXPECT_GE(idle, 50ms) << "the loop did not block after the grace";
  EXPECT_GT(backend.polls, 45) << "the loop did not spin through the grace before blocking";

  // The contrast: after its one event a LOW_POWER backend blocks at once and is not polled while idle.
  PipeBackend low;
  runtime::Loop low_loop{&low};
  low.arrive();
  EXPECT_TRUE(low_loop.step(500ms));
  EXPECT_FALSE(low_loop.step(20ms));
  EXPECT_EQ(low.polls, 1) << "a LOW_POWER backend was polled while idle";
}

// A loop that probes before it blocks pays three syscalls per message: a probing poll (EAGAIN), the block and the
// poll that delivers. When the last poll emptied the backend and the loop blocks, it blocks first and polls when the
// descriptor says so. That is two syscalls per message.
TEST(Loop, ABlockingLoopDoesNotProbeAnEmptiedBackendBeforeBlocking) {
  PipeBackend backend;
  runtime::Loop loop{&backend};
  ASSERT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK);

  backend.arrive();
  EXPECT_TRUE(loop.step(50ms));  // the event: delivered by a poll that emptied the pipe
  EXPECT_EQ(backend.polls, 1);

  EXPECT_FALSE(loop.step(20ms));  // idle: blocks on the descriptor, no probing poll first
  EXPECT_EQ(backend.polls, 1) << "an emptied backend was probed before the block";

  backend.arrive();
  EXPECT_TRUE(loop.step(50ms));  // readiness ends the block; the poll delivers
  EXPECT_EQ(backend.polls, 2);
}

// A blocking backend whose descriptor wakes the loop while its poll delivers
// nothing: a foreign datagram on the UDP socket, or a send's own completion on
// a ring. A program that reads a step's early return as its timeout would end
// early, as a ping-pong over io_uring would after one round trip.
class WakeWithoutEventBackend : public PipeBackend {
 public:
  int wakes{0};

  std::size_t poll(std::size_t /*unused*/, backends::FrameSink & /*unused*/) override {
    ++polls;
    char byte = 0;
    const ssize_t drained =
        ::read(fds[0], &byte, 1);  // the wake's byte, consumed (the result read: a release build's fortify)
    wakes += drained == 1 ? 1 : 0;
    return 0;
  }
};

// A step bounded by a timeout returns at its deadline, not at a readiness
// wake that delivered nothing. The rule is the one for an arming that asks for
// another poll, applied to the wake.
TEST(Loop, AReadinessWakeWithoutAnEventIsWaitedThroughToTheDeadline) {
  WakeWithoutEventBackend backend;
  runtime::Loop loop{&backend};
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK);

  std::thread waker([&] {
    std::this_thread::sleep_for(20ms);
    backend.arrive();
  });
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(150ms));
  const auto took = std::chrono::steady_clock::now() - start;
  waker.join();

  EXPECT_GE(took, 120ms) << "the step returned on a wake that delivered nothing";
  EXPECT_GE(backend.polls, 1) << "the wake was polled";
  EXPECT_EQ(backend.wakes, 1) << "the one wake, consumed once";
}

// An event the backend reports without a frame (a one-sided completion) ends a spinning iteration, so the caller
// that waits for it (a register await) gets control back.
TEST(Loop, AnEventWithoutAFrameEndsASpinningStep) {
  EventOnlyBackend backend;
  runtime::Loop loop{&backend};
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(loop.step(2s));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s)
      << "the step waited for its timeout instead of returning on the event";
  EXPECT_EQ(backend.polls, 3);
}

TEST(Loop, TimersFireInDeadlineOrder) {
  runtime::Loop loop{nullptr};
  std::vector<int> order;
  (void) loop.timeout(30ms, async::Policy::LOW_POWER, [&] { order.push_back(30); });
  (void) loop.timeout(10ms, async::Policy::LOW_POWER, [&] { order.push_back(10); });
  (void) loop.timeout(20ms, async::Policy::LOW_POWER, [&] {
    order.push_back(20);
    loop.stop();
  });

  loop.run();
  EXPECT_EQ(order, (std::vector<int>{10, 20}));  // the 30 ms one is still armed when run() returns
}

TEST(Loop, ACronRebasesWhenLateAndNeverCatchesUp) {
  runtime::Loop loop{nullptr};
  int ticks = 0;
  std::vector<std::chrono::steady_clock::time_point> tick_times;
  (void) loop.cron(10ms, async::Policy::LOW_POWER, [&] {
    tick_times.push_back(std::chrono::steady_clock::now());
    if (++ticks == 1) {
      std::this_thread::sleep_for(35ms);  // a body three periods long
    }
    if (ticks == 3) {
      loop.stop();
    }
  });

  loop.run();
  ASSERT_EQ(ticks, 3);
  EXPECT_GE(tick_times[1] - tick_times[0], 35ms) << "the second run waited for the body";
  EXPECT_GE(tick_times[2] - tick_times[1], 8ms)
      << "no catching up: the cron rebased to a full period after the late run";
}

// The posts between two runs of the slow body are still served.
TEST(Loop, ASlowCronRebasesAndRunsOnceAnIteration) {
  runtime::Loop loop{nullptr};
  int ticks = 0;
  int posts = 0;
  (void) loop.cron(5ms, async::Policy::LOW_POWER, [&] {
    if (++ticks <= 2) {
      std::this_thread::sleep_for(20ms);
    }
    loop.post([&] { ++posts; });
    if (ticks == 4) {
      loop.stop();
    }
  });

  loop.run();
  EXPECT_EQ(ticks, 4);
  EXPECT_EQ(posts, 4) << "every iteration drained the task the previous run posted";
}

// The second run is driven by step(), which is usable after stop().
TEST(Loop, ATimeoutRunsOnceAndResetRunsItAgain) {
  runtime::Loop loop{nullptr};
  int fired = 0;
  async::TimerHandle handle = loop.timeout(10ms, async::Policy::LOW_POWER, [&] { ++fired; });
  (void) loop.timeout(50ms, async::Policy::LOW_POWER, [&] { loop.stop(); });

  loop.run();
  EXPECT_EQ(fired, 1);
  EXPECT_FALSE(handle.armed());

  handle.reset();
  EXPECT_TRUE(handle.armed());
  const auto give_up = std::chrono::steady_clock::now() + 500ms;
  while (fired < 2 && std::chrono::steady_clock::now() < give_up) {
    (void) loop.step(5ms);
  }
  EXPECT_EQ(fired, 2);
  EXPECT_FALSE(handle.armed());
}

TEST(Loop, AHandlesStopPreventsTheRun) {
  runtime::Loop loop{nullptr};
  int fired = 0;
  async::TimerHandle handle = loop.timeout(10ms, async::Policy::LOW_POWER, [&] { ++fired; });
  handle.stop();
  (void) loop.timeout(30ms, async::Policy::LOW_POWER, [&] { loop.stop(); });
  loop.run();
  EXPECT_EQ(fired, 0);
  EXPECT_FALSE(handle.armed());
}

TEST(Loop, AStaleHandleThrowsByCode) {
  async::TimerHandle none;
  EXPECT_FALSE(none.valid());

  std::optional<ErrorCode> code;
  try {
    none.reset();
  } catch (const LogicError &error) {
    code = error.code();
  }
  EXPECT_EQ(code, ErrorCode::STALE_TIMER_HANDLE);
}

TEST(Loop, APostFromAnotherThreadRunsOnTheLoopThread) {
  runtime::Loop loop{nullptr};
  std::thread::id ran_on;
  std::thread poster([&] {
    loop.post([&] {
      ran_on = std::this_thread::get_id();
      loop.stop();
    });
  });

  loop.run();
  poster.join();
  EXPECT_EQ(ran_on, std::this_thread::get_id());
}

TEST(Loop, StepReturnsFalseWhenIdleAndTrueForAPostedTask) {
  runtime::Loop loop{nullptr};
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(20ms));
  EXPECT_GE(std::chrono::steady_clock::now() - start, 20ms) << "an idle step waits for its timeout";
  loop.post([] {});
  EXPECT_TRUE(loop.step(0ms)) << "a posted task is work";
}

// The wake, not the next frame, ends a blocked run.
TEST(Loop, StopFromAnotherThreadWakesABlockedRun) {
  runtime::Loop loop{nullptr};
  const auto done = std::async(std::launch::async, [&] { loop.run(); });
  std::this_thread::sleep_for(50ms);  // blocked in ::poll on the wake descriptor: no timer, no backend
  const auto start = std::chrono::steady_clock::now();
  loop.stop();
  ASSERT_EQ(done.wait_for(1s), std::future_status::ready) << "run() did not return within 1 s of stop()";
  EXPECT_LT(std::chrono::steady_clock::now() - start, 100ms);
}

TEST(Loop, APostAfterStopIsDroppedAndCounted) {
  runtime::Loop loop{nullptr};
  int ran = 0;
  loop.post([&] {
    loop.stop();
    loop.post([&] { ++ran; });
  });

  loop.run();
  EXPECT_EQ(ran, 0);
  EXPECT_EQ(loop.dropped_posts(), 1U);
}

// A callback must not pump the loop it runs in.
TEST(Loop, StepInsideACallbackIsRefusedByCode) {
  runtime::Loop loop{nullptr};
  std::optional<ErrorCode> code;
  loop.post([&] {
    try {
      (void) loop.step(0ms);
    } catch (const LogicError &error) {
      code = error.code();
    }
    loop.stop();
  });

  loop.run();
  EXPECT_EQ(code, ErrorCode::REENTRANT_STEP);
}

TEST(Loop, StepFromAnotherThreadWhileRunningIsRefusedByCode) {
  runtime::Loop loop{nullptr};
  std::optional<ErrorCode> code;
  (void) loop.cron(5ms, async::Policy::LOW_POWER, [] {});
  const auto run = std::async(std::launch::async, [&] { loop.run(); });
  std::this_thread::sleep_for(20ms);

  try {
    (void) loop.step(0ms);
  } catch (const LogicError &error) {
    code = error.code();
  }

  loop.stop();
  run.wait();
  EXPECT_EQ(code, ErrorCode::OFF_LOOP_THREAD);
}

TEST(Loop, TheWaitModeFollowsTheMostDemandingArmedTimer) {
  runtime::Loop loop{nullptr};
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK);

  async::TimerHandle balanced = loop.cron(1ms, async::Policy::BALANCED, [] {});
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED);
  async::TimerHandle spinning = loop.cron(50us, async::Policy::HIGH_THROUGHPUT, [] {});
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);

  spinning.stop();
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED);
  balanced.stop();
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK);

  async::TimerHandle automatic = loop.cron(10us, async::Policy::AUTO, [] {});  // AUTO resolves by the interval
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);
  automatic.stop();
}

// Change 7 of 7 (event-loop fix): the loop now counts its armed timers per policy instead of scanning them.
// This test checks that the counts stay right. Arming a timer twice counts it once, stopping it twice removes it once,
// and a timeout that fires removes itself.
TEST(Loop, ReArmingAndStoppingTwiceKeepTheArmedCountsCorrect) {
  // A loop with no backend, so only the armed timers decide how it waits.
  runtime::Loop loop{nullptr};

  // Arming twice counts once. The timer is armed when it is created, and each reset arms it again. An hour is long
  // enough that it never fires during the test.
  async::TimerHandle spinning = loop.timeout(1h, async::Policy::HIGH_THROUGHPUT, [] {});
  spinning.reset();
  spinning.reset();

  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);

  // One stop leaves no timer armed. If each arm had been counted, two would still be counted here.
  spinning.stop();
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK) << "one stop undoes any number of arms";

  // Stopping a stopped timer changes nothing.
  // If it subtracted again, the count would wrap to a huge number and the mode would be SPIN.
  spinning.stop();
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK) << "a second stop counts nothing out";

  // A BALANCED cron alone makes the loop wait in the BALANCED mode.
  async::TimerHandle balanced = loop.cron(1h, async::Policy::BALANCED, [] {});
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED) << "the cron is the only armed timer";

  // When a timeout fires, it is disarmed and removed from the count.
  // Its body sets `fired`, so the test can wait for it.
  bool fired = false;
  const async::TimerHandle once = loop.timeout(1ms, async::Policy::HIGH_THROUGHPUT, [&] { fired = true; });

  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);

  // Run the loop, one iteration of at most 10 ms at a time, until the timeout fires.
  while (!fired) {
    (void) loop.step(10ms);
  }

  // Only the BALANCED cron is left armed.
  EXPECT_FALSE(once.armed());
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED) << "a fired timeout is no longer armed";

  // Leave no timer armed when the test ends.
  balanced.stop();
}

TEST(Loop, AHandleUsedFromAnotherThreadPostsItsOperation) {
  runtime::Loop loop{nullptr};
  int fired = 0;
  std::thread other;
  async::TimerHandle handle = loop.timeout(1s, async::Policy::LOW_POWER, [&] {
    ++fired;
    loop.stop();
  });

  loop.post([&] {
    other = std::thread([&] { handle.arm(10ms); });
  });  // spawned from inside run(): the arm comes from another thread while the loop runs
  const auto start = std::chrono::steady_clock::now();
  loop.run();
  other.join();

  EXPECT_EQ(fired, 1);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms)
      << "the re-arm to 10 ms was applied, not the original second";
}

TEST(Loop, HighRateResetsSuppressATimeout) {
  runtime::Loop loop{nullptr};
  int fired = 0;
  async::TimerHandle deadline = loop.timeout(5ms, async::Policy::LOW_POWER, [&] { ++fired; });
  int resets = 0;
  async::TimerHandle heartbeat = loop.cron(1ms, async::Policy::LOW_POWER, [&] {
    deadline.reset();
    if (++resets == 50) {
      heartbeat.stop();
    }
  });

  (void) loop.timeout(100ms, async::Policy::LOW_POWER, [&] { loop.stop(); });
  loop.run();
  EXPECT_EQ(fired, 1) << "never while the resets flowed, once within a period after they stopped";
}

// A condition the loop cannot recover from is an EnvironmentError out of
// run(), with the loop left stopped. A later run() returns at once instead of
// polling a dead backend, and every destructor runs. A step() after a stop
// still polls: the caller asked for an iteration.
TEST(Loop, AnErrorOutOfRunLeavesTheLoopStopped) {
  struct Dying : public PipeBackend {
    std::size_t poll(std::size_t /*unused*/, backends::FrameSink & /*unused*/) override {
      ++polls;
      throw EnvironmentError(ErrorCode::VERBS_POLL, "the device is gone");
    }
  } backend;

  runtime::Loop loop(&backend);
  try {
    loop.run();
    FAIL() << "run() returned";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::VERBS_POLL);
  }

  EXPECT_TRUE(loop.stopped()) << "the loop was not left stopped";
  const int polls = backend.polls;
  loop.run();  // returns at once: nothing is polled again
  EXPECT_EQ(backend.polls, polls);
}

// The grace is an option (Options::balanced_grace). This is the mirror of
// ABalancedBackendKeepsPollingForAGraceAfterAnEvent: with the grace set to
// zero the loop blocks at once after an event and never polls for the second
// one. The default grace of 200 µs would have caught it at poll 40.
TEST(Loop, AZeroGraceBlocksAtOnce) {
  GraceBackend backend;
  backend.second_event_at = 40;
  runtime::Loop loop{&backend};

  EXPECT_EQ(loop.grace(), runtime::Loop::DEFAULT_GRACE);
  EXPECT_EQ(runtime::Loop::DEFAULT_GRACE, std::chrono::microseconds(200));
  loop.set_grace(std::chrono::microseconds(0));
  EXPECT_EQ(loop.grace(), std::chrono::microseconds(0));

  EXPECT_TRUE(loop.step(500ms));  // the first event
  EXPECT_FALSE(loop.step(50ms)) << "with no grace the loop blocks at once and never polls for the second event";
  EXPECT_LT(backend.polls, 40);
}

// A handle's armed() and elapsed() from another thread read the entry's
// atomics while the loop runs: no post, no throw.
TEST(Loop, AHandlesArmedAndElapsedReadFromAnotherThread) {
  runtime::Loop loop{nullptr};
  std::thread other;
  bool armed_seen = false;
  async::Duration first{};
  async::Duration second{};
  async::TimerHandle handle = loop.cron(200ms, async::Policy::LOW_POWER, [&] { loop.stop(); });

  loop.post([&] {
    other = std::thread([&] {
      armed_seen = handle.armed();
      first = handle.elapsed();
      std::this_thread::sleep_for(5ms);
      second = handle.elapsed();
      loop.stop();
    });
  });

  loop.run();
  other.join();
  EXPECT_TRUE(armed_seen);
  EXPECT_GT(second, first) << "elapsed grows between two reads";
  EXPECT_LT(second, 200ms) << "and stays below the interval the cron was armed with";
}

// A step whose timeout is already past on an idle loop returns at once: the
// block's wait is clamped to zero, never negative.
TEST(Loop, AStepWithAPastTimeoutReturnsAtOnce) {
  runtime::Loop loop{nullptr};
  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(-5ms));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 50ms) << "a past deadline is a zero wait, not a negative one";
}

// A posted task that throws leaves step() with its exception. The tasks behind
// it are dropped and counted, and the loop is not left mid-queue.
TEST(Loop, APostedTaskThatThrowsDropsAndCountsTheTasksBehindIt) {
  runtime::Loop loop{nullptr};
  int ran = 0;
  loop.post([] { throw std::runtime_error("the first task fails"); });
  loop.post([&] { ++ran; });
  loop.post([&] { ++ran; });

  EXPECT_THROW((void) loop.step(0ms), std::runtime_error);
  EXPECT_EQ(ran, 0) << "the tasks behind the throw never ran";
  EXPECT_EQ(loop.dropped_posts(), 2U);

  EXPECT_FALSE(loop.step(0ms)) << "a further step finds nothing queued";
  EXPECT_EQ(ran, 0);
}

namespace {
// A backend whose arming keeps asking the loop to poll again while nothing
// arrives on its descriptor. This is AF_XDP with a TX wake-up refused, and
// still refused after its retry.
class PollAgainBackend : public PipeBackend {
 public:
  int armings{0};
  bool frame_on_arming{false};  // the RDMA shape: the arming found a frame, the next poll delivers it

  bool arm_readiness() override {
    ++armings;
    if (frame_on_arming) {
      frame_on_arming = false;
      arrive();
    }
    return true;
  }
};
}  // namespace

// A step bounded by a timeout returns at its deadline, not the moment the
// arming asks for another poll. A step that returned early would make a
// program that sends, then steps for a while, spin. A ping-pong responder's
// announce every 100 ms would become one per iteration, each dropped into a
// ring the kernel does not drain.
TEST(Loop, AStepKeepsPollingUntilItsDeadlineWhileTheArmingAsksForAnotherPoll) {
  PollAgainBackend backend;
  runtime::Loop loop{&backend};

  constexpr auto requested = 40ms;
  const auto start = std::chrono::steady_clock::now();
  const bool did = loop.step(requested);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_FALSE(did) << "nothing arrived: nothing done";
  EXPECT_GE(elapsed, requested) << "the step returned before its deadline";
  EXPECT_LT(elapsed, 10 * requested);
  EXPECT_GT(backend.armings, 1) << "the kick was retried (armed again) while the step waited";
  EXPECT_GT(backend.polls, 1) << "the backend was polled again while the step waited";
}

TEST(Loop, AFrameTheArmingFoundIsDeliveredByTheSameStep) {
  PollAgainBackend backend;
  backend.frame_on_arming = true;
  runtime::Loop loop{&backend};
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(loop.step(2s)) << "the frame the arming found";
  EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms) << "delivered at once, not at the deadline";
}

// The power level is the floor of the loop's wait mode for every backend.
// AUTO leaves the backend's own.
TEST(Loop, ThePowerLevelFloorsTheWaitMode) {
  PipeBackend backend;  // its idle policy is the base's LOW_POWER
  runtime::Loop loop{&backend};
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK);

  loop.set_power_level(async::Policy::HIGH_THROUGHPUT);
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::SPIN);
  loop.set_power_level(async::Policy::BALANCED);
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BALANCED);
  loop.set_power_level(async::Policy::AUTO);
  EXPECT_EQ(loop.wait_mode(), runtime::WaitMode::BLOCK) << "Auto: the backend's";
}

// The wait itself follows the floor, not only what `wait_mode()` reports. The backend here blocks when idle (the
// base's LOW_POWER policy). Under HIGH_THROUGHPUT an idle step polls it until the step's bound. Under BALANCED the step
// polls through the grace and then blocks. Under AUTO it blocks at once and polls nothing.
TEST(Loop, AnIdleStepWaitsByThePowerLevel) {
  PipeBackend backend;
  runtime::Loop loop{&backend};
  backend.arrive();
  ASSERT_TRUE(loop.step(50ms));  // one event, so the backend is known empty and a blocking step blocks first
  const int after_event = backend.polls;

  EXPECT_FALSE(loop.step(20ms));
  EXPECT_EQ(backend.polls, after_event) << "AUTO on a LOW_POWER backend: the idle step blocks and polls nothing";

  loop.set_power_level(async::Policy::HIGH_THROUGHPUT);
  const auto spin_start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(20ms));
  EXPECT_GE(std::chrono::steady_clock::now() - spin_start, 20ms);
  const int after_spin = backend.polls;
  EXPECT_GT(after_spin - after_event, 100) << "HIGH_THROUGHPUT: the idle step spins on the backend to its bound";

  loop.set_power_level(async::Policy::BALANCED);
  loop.set_grace(2ms);
  const auto grace_start = std::chrono::steady_clock::now();
  EXPECT_FALSE(loop.step(40ms));
  EXPECT_GE(std::chrono::steady_clock::now() - grace_start, 40ms) << "Balanced: the step blocks after the grace";
  const int in_grace = backend.polls - after_spin;
  EXPECT_GT(in_grace, 5) << "Balanced: the idle step polls through the grace before it blocks";

  loop.set_power_level(async::Policy::AUTO);
  const int before_auto = backend.polls;
  EXPECT_FALSE(loop.step(20ms));
  EXPECT_LE(backend.polls - before_auto, 1) << "AUTO again: the backend's own policy, a block";
}
