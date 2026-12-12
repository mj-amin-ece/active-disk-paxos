#pragma once

#include "backends/backend.h"
#include "runtime/actions/routine_table.h"
#include "runtime/async/timer_handle.h"
#include "runtime/async/types.h"
#include "system/cpu/isolation.h"
#include "utils/policy.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <queue>
#include <thread>
#include <vector>

/*
 * The event loop (layer 8, runtime): one instance's iteration, run by the thread inside `run()` or `step()`. An
 * iteration runs the posted tasks, the due timers, a poll of the backend into the routine table, and the wait by
 * the wait mode. The timer handles and `post()` follow the thread rule. The facade owns one and hands it the
 * backend; the register engine drives its batches as the loop's timers and routines.
 */

/** What `Commpass::run()` is made of, outside the facade (layer 8). */
namespace commpass::runtime {

/** How an idle iteration waits: derived from the armed timers' policies and the idle policy. \see Loop::wait_mode */
enum class WaitMode : std::uint8_t { SPIN, BALANCED, BLOCK };

namespace detail {
/** One entry of the loop's timer table; a handle points at it (the table is a deque, so it never relocates). */
struct Timer {
  async::Duration period{};
  bool periodic{false};
  async::Policy policy{async::Policy::LOW_POWER};
  std::function<void()> body;
  async::SteadyTime deadline;      ///< loop thread only
  std::uint32_t arming{0};         ///< bumped by every arm, reset or stop: a due node of an older arming is skipped
  std::atomic<bool> armed{false};  ///< read by handles from any thread
  std::atomic<std::int64_t> armed_at_ns{0};  ///< when it was last armed, on the steady clock; read like `armed`
};
}  // namespace detail

/**
 * One instance's event loop: the routine table it dispatches to, the timers, the posted work and the wake
 * descriptor, run by the thread inside `run()` or `step()`. Not movable: handles and sinks point into it.
 *
 * The thread model: the thread inside `run()` or `step()` is the loop thread. `stop()`, `post()` and the
 * `TimerHandle` methods may be called from any thread. The first thread that ran or stepped the loop is its thread
 * for the loop's life. `step()`, `cron()` and `timeout()` from any other thread throw `LogicError`
 * (`off-loop-thread`), between two steps and after `run()` returned too. `step()` from inside a callback of this
 * loop throws `LogicError` (`reentrant-step`).
 */
class Loop {
 public:
  /** Frames per iteration: a due timer waits for at most one batch. */
  static constexpr std::size_t MAX_POLL = 8;

  /** The wait policies a timer resolves to, one armed count each: LOW_POWER, BALANCED, HIGH_THROUGHPUT. */
  static constexpr std::size_t RESOLVED_POLICIES = 3;

  /**
   * The default grace of a `Policy::BALANCED` backend: after an event the loop keeps polling this long before it
   * blocks. The next message of a request-reply exchange is then caught by a poll, not by a wake-up. The value is
   * the order of a round trip through the kernel's UDP stack. `Options::balanced_grace` sets the instance's: \see
   * set_grace.
   */
  static constexpr async::Duration DEFAULT_GRACE = std::chrono::microseconds(200);

  /**
   * `backend` may be null (a single node): nothing is polled, the loop waits on its wake descriptor.
   * \throws `EnvironmentError` (`loop-descriptor`) when the wake descriptor cannot be created.
   */
  explicit Loop(backends::Backend *backend);

  /** Closes the wake descriptor; the posted tasks never run are dropped and counted; no thread to join. */
  ~Loop();
  Loop(const Loop &) = delete;
  Loop &operator=(const Loop &) = delete;
  Loop(Loop &&) = delete;
  Loop &operator=(Loop &&) = delete;

  [[nodiscard]] RoutineTable &routines() noexcept { return m_routines; }

  /** Set the BALANCED grace in force (\see DEFAULT_GRACE); zero blocks at once after an event. */
  void set_grace(async::Duration grace) noexcept { m_grace = grace; }

  /** The BALANCED grace in force. \see set_grace */
  [[nodiscard]] async::Duration grace() const noexcept { return m_grace; }

  /** Set the power level (`SystemConfiguration::power_level`): the floor of the wait for every backend. AUTO leaves
   * the backend's own idle policy. */
  void set_power_level(async::Policy level) noexcept {
    m_power_level = level;
    refresh_idle_policy();
  }

  [[nodiscard]] async::Policy power_level() const noexcept { return m_power_level; }

  /** Set the backend to poll: the facade hands over the one it constructs, before `run()`; a single node keeps none. */
  void set_backend(backends::Backend *backend) noexcept {
    m_backend = backend;
    m_backend_drained = false;
    m_backend_policy = backend != nullptr ? backend->idle_policy() : async::Policy::LOW_POWER;
    m_readiness_fd = backend != nullptr ? backend->readiness_fd() : -1;
    refresh_idle_policy();
  }

  /**
   * One iteration: run the posted tasks, run the due timers in deadline order, and poll up to MAX_POLL frames into
   * the routine table. When nothing happened, wait by the wait mode until the nearest deadline, `timeout` or an
   * event (a frame, a wake). A cron re-arms itself at `deadline + period`, rebased to now when late; a timeout stays
   * disarmed. After `stop()` an iteration never waits.
   * \return whether it did anything (a task, a timer, a frame).
   * \throws `LogicError` (`reentrant-step`) when called from inside a callback of this loop.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's: the first that ran or
   *         stepped it.
   */
  bool step(std::optional<async::Duration> timeout = std::nullopt);

  /**
   * `step()` until `stop()`, then the tasks posted before the stop. An error a callback or the backend throws leaves
   * the loop stopped before it propagates.
   * \throws `LogicError` (`reentrant-step`) when called from inside a callback of this loop.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's.
   */
  void run();

  /** Any thread: set the flag and wake a blocked iteration. Idempotent; sticky. */
  void stop() noexcept;

  /** Whether `stop()` was called (sticky): `run()` returns, an iteration never waits. Any thread. */
  [[nodiscard]] bool stopped() const noexcept { return m_stop.load(std::memory_order_acquire); }

  /** Any thread: run `task` on the loop thread at the start of its next iteration (one unbounded queue). After
   * `stop()` the task is dropped and counted. */
  void post(std::function<void()> task);

  /** The posted tasks that never ran: posted after `stop()`, behind a task that threw, or pending at destruction. Any
   * thread. */
  [[nodiscard]] std::uint64_t dropped_posts() const noexcept { return m_dropped_posts.load(std::memory_order_relaxed); }

  /** Add a periodic timer, armed at once (first run at now + interval). `Policy::AUTO` resolves by the interval.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's. */
  async::TimerHandle cron(async::Duration interval, async::Policy policy, std::function<void()> body);

  /** Add a one-shot timer, armed at once (runs at now + duration, then stays disarmed until the handle re-arms it).
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's. */
  async::TimerHandle timeout(async::Duration duration, async::Policy policy, std::function<void()> body);

  /**
   * The most demanding of the armed timers' policies and the backend's idle policy: HIGH_THROUGHPUT gives SPIN,
   * BALANCED gives BALANCED, LOW_POWER gives BLOCK. The power level, when not AUTO, is the floor. A BALANCED backend's
   * share of the wait is the grace spin before the block. A BALANCED timer's is the block for three quarters of the
   * time to its deadline, then the spin to it.
   */
  [[nodiscard]] WaitMode wait_mode() const;

  /** True when this thread is the loop's (the first that ran or stepped it, for the loop's life) or no thread has
   * yet. */
  [[nodiscard]] bool on_loop_thread() const noexcept;

  [[nodiscard]] int wake_fd() const noexcept { return m_wake_fd; }

 private:
  friend class async::TimerHandle;

  struct Due {
    async::SteadyTime deadline;
    std::uint32_t id = 0;
    std::uint32_t arming = 0;

    /** The heap's order: the earlier deadline first, the lower id among equals. */
    [[nodiscard]] bool operator>(const Due &other) const noexcept {
      return deadline != other.deadline ? deadline > other.deadline : id > other.id;
    }
  };

  struct PostNode {
    std::function<void()> task;
    PostNode *next;
  };

  struct RoutineSink : public backends::FrameSink {
    RoutineTable &routines;

    /** The sink over the loop's routine table: a polled frame goes to the routines of its tag. */
    explicit RoutineSink(RoutineTable &table) : routines(table) {}

    void operator()(net::Frame<> &frame) override { routines.execute(frame); }
  };

  /** Arm `timer` to fire `after` from now; on another thread the call posts itself to the loop (\see TimerHandle). */
  void arm_timer(detail::Timer &timer, std::uint32_t id, async::Duration after);

  /** Arm `timer` again with its last period; on another thread the call posts itself to the loop. */
  void reset_timer(detail::Timer &timer, std::uint32_t id);

  /** Disarm `timer`; on another thread the call posts itself to the loop. */
  void stop_timer(detail::Timer &timer, std::uint32_t id);

  /** Whether a timer fires once or at every period. */
  enum class Repeat : std::uint8_t { ONCE, EVERY };

  /**
   * One more entry of the timer table, its policy resolved from the period, armed at once. Loop thread only.
   * \return the entry's index: the handle's id.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's.
   */
  std::uint32_t add_timer(async::Duration period, Repeat repeat, async::Policy policy, std::function<void()> body,
                          const char *what);

  /** Push a due node for the entry `id`, at its deadline and arming. */
  void push_due(std::uint32_t id);

  /**
   * Take the loop thread for this call, then mark the thread as inside `run()` or `step()`.
   * \return whether this call took the inside marker and must release it.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's.
   */
  [[nodiscard]] bool claim_loop_thread(const char *what);

  /** Clear the inside marker. */
  void release_loop_thread() noexcept;

  /**
   * Holds the loop-thread claim of one `run()` or `step()` for its scope. The constructor calls `claim_loop_thread`,
   * and the destructor calls `release_loop_thread` when this call took the marker. It is defined in the source file,
   * beside its two users.
   */
  class ThreadClaim;

  /**
   * Run the iteration itself, on the loop thread.
   * \throws `LogicError` (`reentrant-step`) when called from inside a callback of this loop.
   */
  bool iterate(std::optional<async::Duration> timeout);

  /** Run every task posted so far, oldest first. \return the tasks that ran. */
  std::size_t drain_posts();

  /** Run the timers whose deadline has passed; reads the clock only when a due node is queued. \return the bodies
   * that ran. */
  std::size_t run_due_timers();

  /** The most demanding armed timer's policy, read from the armed counts; LOW_POWER when none. */
  [[nodiscard]] async::Policy armed_policy() const;

  // Change 7 of 7: the event-loop fix, counting the armed timers.
  // Purpose: armed_policy() reads the policy from these counts instead of scanning every timer of the program.
  /**
   * Count `timer` in or out of `m_armed_count` when its armed flag changes, so re-arming an armed timer or stopping a
   * stopped one counts nothing. Loop thread only.
   * \param timer the entry, before its flag is stored
   * \param armed the flag it is about to take
   */
  void count_armed(const detail::Timer &timer, bool armed);

  /** Deletes the posted tasks from `node` on without running them, and counts each in `dropped_posts()`. */
  void drop_posts(PostNode *node) noexcept;

  /** Recompute `m_armed_policy`: when a timer is armed, stopped or fires. */
  void refresh_armed_policy() { m_armed_policy = armed_policy(); }

  /** Recompute `m_idle_policy`: when the backend or the power level is set. */
  void refresh_idle_policy() noexcept;

  /** The earliest deadline among the armed timers, or none. */
  [[nodiscard]] std::optional<async::SteadyTime> nearest_deadline() const;

  /** Waits while idle, by the idle policy and the armed timers' policy. \return the frames delivered while
   * spinning, or by the poll that follows a block ended by readiness. */
  std::size_t wait(std::optional<async::SteadyTime> until);

  /** How a block ended. DEADLINE: the deadline passed or a signal arrived. EVENT: a wake, readiness, a post or a stop.
   * POLL_AGAIN: no wait at all, the arming asked for another poll. */
  enum class Blocked : std::uint8_t { DEADLINE, EVENT, POLL_AGAIN };

  /** Block on the two descriptors until `until` or an event, the arming first. \return how the block ended. */
  Blocked block(std::optional<async::SteadyTime> until);

  /** Block, then poll, and block again while the arming asks for another poll and nothing arrives.
   * \return the frames delivered, or nothing at the deadline. */
  std::optional<std::size_t> block_and_poll(std::optional<async::SteadyTime> until);

  /** Poll up to MAX_POLL frames into the routine table, as a callback of this loop, and note whether that emptied the
   * backend (`m_backend_drained`). Needs a backend. \return the frames delivered. */
  std::size_t poll_backend();

  /** Poll once the iteration's block ended on readiness. \return the frames delivered. */
  std::size_t poll_after_readiness();

  /** Poll without blocking until frames arrive, `until` passes, a stop or a post. \return the frames the first
   * non-empty poll delivered; 0 otherwise. */
  std::size_t spin(std::optional<async::SteadyTime> until);

  /** Signal the wake descriptor. */
  void wake() const noexcept;

  backends::Backend *m_backend;

  /** The last poll delivered fewer than MAX_POLL: the backend is empty, so a blocking iteration blocks before it probes
   * (the UDP cost: two syscalls per message, not three). Cleared by readiness. */
  bool m_backend_drained{false};

  /** The backend's idle policy, read at `set_backend`: no virtual call on an iteration. */
  async::Policy m_backend_policy{async::Policy::LOW_POWER};

  /** The floor of the wait (set_power_level); AUTO: none. */
  async::Policy m_power_level{async::Policy::AUTO};

  /** What an idle loop does when no timer asks for more: the backend's idle policy raised to the power level.
   * Computed when either is set, so an iteration reads one member. */
  async::Policy m_idle_policy{async::Policy::LOW_POWER};

  /** The backend's readiness descriptor, read at `set_backend`; -1 when it has none. */
  int m_readiness_fd{-1};

  /** The BALANCED grace: DEFAULT_GRACE unless the facade set Options::balanced_grace. */
  async::Duration m_grace{DEFAULT_GRACE};

  /** The armed timers' most demanding policy, refreshed when one is armed, stopped or fires: no scan on an iteration
   * (the spin's per-frame cost). */
  async::Policy m_armed_policy{async::Policy::LOW_POWER};

  // Change 7 of 7: the event-loop fix, counting the armed timers.
  // The loop reads the armed policy from these counts instead of scanning every timer in m_timers. Choosing
  // how to wait then costs the same for any number of timers, and the ADP client adds one per register.
  /**
   * The armed timers of each policy, indexed by its rank: LOW_POWER, BALANCED, HIGH_THROUGHPUT. count_armed() keeps
   * them up to date.
   */
  std::array<std::uint32_t, RESOLVED_POLICIES> m_armed_count{};
  std::deque<detail::Timer> m_timers;  ///< never relocates: a handle points at its entry
  std::priority_queue<Due, std::vector<Due>, std::greater<>> m_due;

  /** The intrusive MPSC stack: pushed with a CAS on the head, taken whole with an exchange, run oldest first. */
  std::atomic<PostNode *> m_posts{nullptr};
  int m_wake_fd;
  std::atomic<bool> m_stop{false};
  std::atomic<std::uint64_t> m_dropped_posts{0};
  std::atomic<std::thread::id> m_inside;  ///< the thread inside run() or step(), or the default id

  /** The first thread that ran or stepped the loop: its thread for the loop's life; the default id until then. */
  std::atomic<std::thread::id> m_loop_thread;
  bool m_in_callback{false};

  /** Declared after the timers, the posts and the descriptors above it, so destroyed before them; the sink below
   * refers to it and goes first. */
  RoutineTable m_routines;
  RoutineSink m_sink{m_routines};  ///< refers to m_routines: declared after it, destroyed first
};

}  // namespace commpass::runtime
