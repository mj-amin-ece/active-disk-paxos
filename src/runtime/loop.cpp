#include "runtime/loop.h"

#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>

/*
 * The loop's iteration (layer 8, runtime), in the order its parts run: the thread rule (claim, release), the posted
 * tasks, the timers, the poll, the idle wait. The wait is a spin, the BALANCED grace or a block on the two
 * descriptors, chosen by the idle policy and the armed timers' policy. `runtime/loop.h` states each function's
 * contract and the thread model.
 */

namespace commpass::runtime {

namespace {

/** The nanoseconds in a second: splits a wait into the two fields of a `timespec`. */
constexpr std::int64_t NANOSECONDS_PER_SECOND = 1'000'000'000;

/** Marks the loop as inside a callback for the scope, restored however the callback leaves. */
struct CallbackGuard {
  bool &flag;

  explicit CallbackGuard(bool &flag_to_set) : flag(flag_to_set) { flag = true; }

  ~CallbackGuard() { flag = false; }

  CallbackGuard(const CallbackGuard &) = delete;
  CallbackGuard &operator=(const CallbackGuard &) = delete;
};

std::int64_t to_ns(async::SteadyTime time) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

// Change 7 of 7 (event-loop fix): rank now stands on its own, outside more_demanding, because the armed counts use
// it as their index.
/**
 * The rank of a policy, the more demanding the higher: HIGH_THROUGHPUT over BALANCED over LOW_POWER. AUTO never
 * reaches it: a timer's policy is resolved when the timer is added, and the power level's AUTO is read as no floor.
 */
std::size_t rank(async::Policy policy) {
  switch (policy) {
    case async::Policy::HIGH_THROUGHPUT: return 2;
    case async::Policy::BALANCED: return 1;
    default: return 0;
  }
}

/** The more demanding of two policies, by their rank. */
async::Policy more_demanding(async::Policy left, async::Policy right) {
  return rank(left) >= rank(right) ? left : right;
}

/**
 * The part of the time to its deadline that the loop blocks for a BALANCED timer: three quarters, as a numerator and
 * a denominator. The core sleeps for most of the wait, and the spin over the last quarter absorbs a late wake-up from
 * the block.
 */
constexpr int BALANCED_BLOCK_NUMERATOR = 3;
constexpr int BALANCED_BLOCK_DENOMINATOR = 4;

/** The message of the two `off-loop-thread` throws. `what` is the entry point called: "step()", "cron()". */
std::string off_loop_thread_message(const char *what) {
  return fmt::format(
      "loop: {} called from a thread other than the loop's (the first thread that ran or stepped the loop is its thread for the loop's life; only stop(), post() and the TimerHandle methods may be called from another)",
      what);
}

}  // namespace

Loop::Loop(backends::Backend *backend) : m_backend(backend), m_wake_fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
  if (m_wake_fd < 0) {
    throw EnvironmentError(ErrorCode::LOOP_DESCRIPTOR, "loop: eventfd failed");
  }
  set_backend(backend);
}

Loop::~Loop() {
  drop_posts(m_posts.exchange(nullptr, std::memory_order_acq_rel));
  ::close(m_wake_fd);
}

void Loop::drop_posts(PostNode *node) noexcept {
  while (node != nullptr) {
    PostNode *next = node->next;
    delete node;
    m_dropped_posts.fetch_add(1, std::memory_order_relaxed);
    node = next;
  }
}

bool Loop::on_loop_thread() const noexcept {
  // Until a thread runs or steps the loop it has no thread, and any thread may register a timer.
  const std::thread::id owner = m_loop_thread.load(std::memory_order_acquire);
  return owner == std::thread::id{} || owner == std::this_thread::get_id();
}

/**
 * Makes two exchanges: `m_loop_thread`, which the first caller takes for the loop's life, then `m_inside`.
 * \param what the entry point, for the message: "run()" or "step()"
 */
bool Loop::claim_loop_thread(const char *what) {
  const std::thread::id self = std::this_thread::get_id();

  // The loop keeps its thread between two steps. A handle used from another thread then posts its operation instead
  // of racing the next step.
  std::thread::id owner{};
  if (!m_loop_thread.compare_exchange_strong(owner, self, std::memory_order_acq_rel) && owner != self) {
    throw LogicError(ErrorCode::OFF_LOOP_THREAD, off_loop_thread_message(what));
  }

  // The exchange fails when this thread is already inside: a callback of the loop called `run()` or `step()`, which
  // `iterate()` refuses. The outer call keeps the marker.
  std::thread::id expected{};
  return m_inside.compare_exchange_strong(expected, self, std::memory_order_acq_rel);
}

void Loop::release_loop_thread() noexcept {
  m_inside.store(std::thread::id{}, std::memory_order_release);
}

/**
 * A claim the constructor refuses (`off-loop-thread`) holds nothing, and its destructor does not run. A call nested
 * in a callback of the loop does not take the marker, so its claim leaves the marker to the outer call.
 */
class Loop::ThreadClaim {
 public:
  ThreadClaim(Loop &loop, const char *what) : m_loop(loop), m_took_marker(loop.claim_loop_thread(what)) {}

  ~ThreadClaim() {
    if (m_took_marker) {
      m_loop.release_loop_thread();
    }
  }

  ThreadClaim(const ThreadClaim &) = delete;
  ThreadClaim &operator=(const ThreadClaim &) = delete;

 private:
  Loop &m_loop;
  bool m_took_marker;
};

bool Loop::step(std::optional<async::Duration> timeout) {
  const ThreadClaim claim(*this, "step()");
  return iterate(timeout);
}

void Loop::run() {
  const ThreadClaim claim(*this, "run()");
  try {
    while (!m_stop.load(std::memory_order_acquire)) {
      (void) iterate(std::nullopt);
    }
    // The tasks posted before the stop run; those posted after it were dropped at post time.
    (void) drain_posts();
  } catch (...) {
    // An error out of a callback or out of the backend leaves the loop stopped. The backend's is an
    // `EnvironmentError` the loop cannot recover from: its socket closed, or a completion queue cannot be polled. A
    // later `run()` returns at once instead of polling a dead backend. A later `step()` still runs one iteration,
    // without a wait.
    m_stop.store(true, std::memory_order_release);
    throw;
  }
}

void Loop::stop() noexcept {
  m_stop.store(true, std::memory_order_release);
  wake();
}

void Loop::wake() const noexcept {
  const std::uint64_t one = 1;
  // The only failure is a full counter (2^64 - 1 pending wakes), which is awake already. The result is read because
  // glibc's fortified build insists, then ignored.
  const ssize_t written = ::write(m_wake_fd, &one, sizeof(one));
  static_cast<void>(written);
}

void Loop::post(std::function<void()> task) {
  if (m_stop.load(std::memory_order_acquire)) {
    m_dropped_posts.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  auto *node = new PostNode{std::move(task), nullptr};
  PostNode *head = m_posts.load(std::memory_order_relaxed);
  do {
    node->next = head;
  } while (!m_posts.compare_exchange_weak(head, node, std::memory_order_acq_rel, std::memory_order_relaxed));
  if (m_loop_thread.load(std::memory_order_acquire) != std::this_thread::get_id()) {
    wake();  // the loop thread's own posts are seen before it blocks (the wait checks the queue)
  }
}

/**
 * Takes the whole stack with one exchange, so a task posted while these run waits for the next iteration. A task
 * that throws ends the drain: the tasks behind it are deleted and counted as dropped, and the throw leaves the loop.
 */
std::size_t Loop::drain_posts() {
  PostNode *head = m_posts.exchange(nullptr, std::memory_order_acq_rel);
  if (head == nullptr) {
    return 0;
  }

  // A push puts the newest task at the head. Reverse the stack, so the tasks run in the order they were posted.
  PostNode *oldest_first = nullptr;
  while (head != nullptr) {
    PostNode *next = head->next;
    head->next = oldest_first;
    oldest_first = head;
    head = next;
  }

  std::size_t ran = 0;
  while (oldest_first != nullptr) {
    std::unique_ptr<PostNode> node(oldest_first);
    oldest_first = oldest_first->next;
    try {
      const CallbackGuard guard(m_in_callback);
      node->task();
    } catch (...) {
      drop_posts(oldest_first);
      throw;
    }
    ++ran;
  }
  return ran;
}

/**
 * Appends the entry to `m_timers`. The table is a deque: an entry never relocates, so a handle may point at it. A
 * timer is registered before the loop runs or from one of its callbacks.
 * \param period the interval (a cron) or the duration (a timeout)
 * \param repeat `Repeat::EVERY` for a cron, which re-arms itself at deadline + period; `Repeat::ONCE` for a timeout,
 *        which stays disarmed after it fires
 * \param policy the wait policy, AUTO resolved by the period
 * \param body what runs on the loop thread when the timer is due
 * \param what the entry point, for the message: "cron()" or "timeout()"
 */
std::uint32_t Loop::add_timer(async::Duration period, Repeat repeat, async::Policy policy, std::function<void()> body,
                              const char *what) {
  if (!on_loop_thread()) {
    throw LogicError(ErrorCode::OFF_LOOP_THREAD, off_loop_thread_message(what));
  }

  const auto id = static_cast<std::uint32_t>(m_timers.size());
  detail::Timer &timer = m_timers.emplace_back();
  timer.period = period;
  timer.periodic = repeat == Repeat::EVERY;
  timer.policy = async::resolve(policy, period);
  timer.body = std::move(body);
  arm_timer(timer, id, period);
  return id;
}

async::TimerHandle Loop::cron(async::Duration interval, async::Policy policy, std::function<void()> body) {
  const std::uint32_t id = add_timer(interval, Repeat::EVERY, policy, std::move(body), "cron()");
  return async::TimerHandle(this, &m_timers[id], id);
}

async::TimerHandle Loop::timeout(async::Duration duration, async::Policy policy, std::function<void()> body) {
  const std::uint32_t id = add_timer(duration, Repeat::ONCE, policy, std::move(body), "timeout()");
  return async::TimerHandle(this, &m_timers[id], id);
}

void Loop::push_due(std::uint32_t id) {
  const detail::Timer &timer = m_timers[id];
  m_due.push(Due{.deadline = timer.deadline, .id = id, .arming = timer.arming});
}

/**
 * The steps on the loop thread, in order. The entry takes `after` as its period, and now plus `after` as its
 * deadline. Its arming counter goes up by one, so `run_due_timers` skips a due node pushed for an earlier arming. The
 * entry's two atomics are stored for the handles that read them from other threads: the time of the arming and the
 * armed flag. A due node is pushed for the new deadline, and the loop's armed policy is recomputed.
 * \param timer the entry
 * \param id its index
 * \param after the duration from now
 */
void Loop::arm_timer(detail::Timer &timer, std::uint32_t id, async::Duration after) {
  if (!on_loop_thread()) {
    post([this, &timer, id, after] { arm_timer(timer, id, after); });
    return;
  }

  const async::SteadyTime now = std::chrono::steady_clock::now();
  timer.period = after;
  timer.deadline = now + after;
  ++timer.arming;
  timer.armed_at_ns.store(to_ns(now), std::memory_order_release);
  // Change 7 of 7 (event-loop fix): count the timer in first, while its flag still holds the old value.
  count_armed(timer, true);
  timer.armed.store(true, std::memory_order_release);
  push_due(id);
  refresh_armed_policy();
}

void Loop::reset_timer(detail::Timer &timer, std::uint32_t id) {
  if (!on_loop_thread()) {
    post([this, &timer, id] { reset_timer(timer, id); });
    return;
  }
  arm_timer(timer, id, timer.period);
}

void Loop::stop_timer(detail::Timer &timer, std::uint32_t id) {
  if (!on_loop_thread()) {
    post([this, &timer, id] { stop_timer(timer, id); });
    return;
  }
  ++timer.arming;  // its due node, if any, is stale from here

  // Change 7 of 7 (event-loop fix): count the timer out before storing its flag.
  count_armed(timer, false);

  timer.armed.store(false, std::memory_order_release);
  refresh_armed_policy();
}

/**
 * Pops the due nodes in deadline order against one reading of the clock. A node whose arming is not its entry's
 * current one is skipped: the timer was stopped or armed again since. A cron is armed for its next period and a
 * timeout disarmed before the body runs, so the body may arm its own timer again.
 */
std::size_t Loop::run_due_timers() {
  if (m_due.empty()) {
    return 0;  // a loop without timers reads no clock here
  }

  const async::SteadyTime now = std::chrono::steady_clock::now();
  std::size_t ran = 0;
  while (!m_due.empty() && m_due.top().deadline <= now) {
    const Due due = m_due.top();
    m_due.pop();
    detail::Timer &timer = m_timers[due.id];
    if (!timer.armed.load(std::memory_order_acquire) || timer.arming != due.arming) {
      continue;  // a node of an arming that was replaced or stopped
    }

    if (timer.periodic) {
      // The next deadline is counted from this one, not from the end of the body, and from the present when it has
      // already passed. A body that arms its own entry again replaces this node.
      async::SteadyTime next = timer.deadline + timer.period;
      if (next <= now) {
        next = now + timer.period;
      }
      timer.deadline = next;
      ++timer.arming;
      push_due(due.id);
    } else {
      // Change 7 of 7 (event-loop fix): a one-shot timer that fired is no longer armed, so count it out.
      count_armed(timer, false);
      timer.armed.store(false, std::memory_order_release);
      refresh_armed_policy();
    }

    {
      const CallbackGuard guard(m_in_callback);
      timer.body();
    }
    ++ran;
  }
  return ran;
}

/**
 * Scans the timer table, not the heap. The heap's top may be a stale node of a replaced arming, and finding the first
 * live node would take a copy of the heap.
 */
std::optional<async::SteadyTime> Loop::nearest_deadline() const {
  std::optional<async::SteadyTime> nearest;
  for (const detail::Timer &timer : m_timers) {
    if (!timer.armed.load(std::memory_order_acquire)) {
      continue;
    }
    if (!nearest || timer.deadline < *nearest) {
      nearest = timer.deadline;
    }
  }
  return nearest;
}

async::Policy Loop::armed_policy() const {
  // Change 7 of 7 (event-loop fix): read the policy from the counts, the most demanding first, instead of scanning
  // m_timers. The cost no longer grows with the number of timers.
  if (m_armed_count[rank(async::Policy::HIGH_THROUGHPUT)] > 0) {
    return async::Policy::HIGH_THROUGHPUT;
  }
  if (m_armed_count[rank(async::Policy::BALANCED)] > 0) {
    return async::Policy::BALANCED;
  }
  return async::Policy::LOW_POWER;
}

// Change 7 of 7 (event-loop fix): the one place that updates the armed counts.
/**
 * Callers run this just before they store the new flag, and only the loop thread stores it, so the flag read here is
 * still the old one. A timer is therefore counted only when its flag really changes.
 * Re-arming an armed timer and stopping a stopped one leave the counts as they are.
 */
void Loop::count_armed(const detail::Timer &timer, bool armed) {
  if (timer.armed.load(std::memory_order_relaxed) == armed) {
    return;
  }
  std::uint32_t &count = m_armed_count[rank(timer.policy)];
  count = armed ? count + 1 : count - 1;
}

void Loop::refresh_idle_policy() noexcept {
  // AUTO sets no floor: LOW_POWER is the least demanding policy, so the backend's own stands.
  const async::Policy floor = m_power_level == async::Policy::AUTO ? async::Policy::LOW_POWER : m_power_level;
  m_idle_policy = more_demanding(floor, m_backend_policy);
}

WaitMode Loop::wait_mode() const {
  switch (more_demanding(m_idle_policy, m_armed_policy)) {
    case async::Policy::HIGH_THROUGHPUT: return WaitMode::SPIN;
    case async::Policy::BALANCED: return WaitMode::BALANCED;
    default: return WaitMode::BLOCK;
  }
}

std::size_t Loop::poll_backend() {
  // The routines a poll dispatches are callbacks of this loop: a step from one is refused, and the backend is never
  // polled while a poll is delivering.
  const CallbackGuard guard(m_in_callback);
  const std::size_t delivered = m_backend->poll(MAX_POLL, m_sink);
  m_backend_drained = delivered < MAX_POLL;
  return delivered;
}

/**
 * Runs the posted tasks, the due timers and the poll, in that order, then waits when none of them did anything. The
 * poll is skipped when the last one emptied the backend and this iteration would block anyway. The readiness
 * descriptor then says when to poll again, so a UDP replica pays two syscalls per message (the block, the receive),
 * not three.
 * \param timeout a bound on the wait, if any
 * \return whether anything happened (a task, a timer, a frame)
 */
bool Loop::iterate(std::optional<async::Duration> timeout) {
  if (m_in_callback) {
    throw LogicError(
        ErrorCode::REENTRANT_STEP,
        "loop: step() from inside a callback of this loop (an action, a timer or a posted task must not pump the loop; use the asynchronous form)");
  }

  // `handled` counts what this iteration did: the tasks it ran, the timers it fired and the frames it delivered.
  std::size_t handled = drain_posts();
  handled += run_due_timers();

  // Block first, without the probing poll, when the last poll emptied the backend, nothing ran and the wait is a
  // plain block.
  const bool block_first = m_backend != nullptr && m_backend_drained && handled == 0 && m_readiness_fd >= 0
      && wait_mode() == WaitMode::BLOCK;
  if (m_backend != nullptr && !block_first) {
    handled += poll_backend();
  }
  if (handled > 0) {
    return true;
  }

  // Nothing happened: wait until the nearest deadline, the caller's bound or an event.
  std::optional<async::SteadyTime> until = nearest_deadline();
  if (timeout.has_value()) {
    const async::SteadyTime deadline = std::chrono::steady_clock::now() + *timeout;
    until = until.has_value() ? std::min(*until, deadline) : deadline;
  }
  return wait(until) > 0;
}

/**
 * After `stop()` there is no wait. The loop spins when either policy is HIGH_THROUGHPUT or the backend has no
 * readiness descriptor. Under a BALANCED idle policy it spins for the grace first and goes on to the block, unless
 * the grace ran into the deadline, a stop or a post. For a BALANCED timer it blocks for three quarters of the time to
 * the deadline, then spins to it. Otherwise it blocks.
 * \param until the nearest deadline or the step's bound, if any
 */
std::size_t Loop::wait(std::optional<async::SteadyTime> until) {
  if (m_stop.load(std::memory_order_acquire)) {
    return 0;
  }

  const async::Policy idle = m_idle_policy;  // the backend's idle policy, raised to the power level
  const async::Policy armed = m_armed_policy;

  // A backend without a descriptor can only be spun on.
  const bool no_descriptor = m_backend != nullptr && m_readiness_fd < 0;
  if (no_descriptor || idle == async::Policy::HIGH_THROUGHPUT || armed == async::Policy::HIGH_THROUGHPUT) {
    return spin(until);
  }

  if (idle == async::Policy::BALANCED) {
    // The grace: the loop keeps polling for `m_grace` before it blocks, so a poll catches the next message of a
    // request-reply exchange. A replica that slept between the messages paid one wake-up per message.
    const async::SteadyTime grace_until = std::chrono::steady_clock::now() + m_grace;
    const bool grace_first = !until.has_value() || grace_until < *until;
    if (const std::size_t delivered = spin(grace_first ? grace_until : *until); delivered > 0) {
      return delivered;
    }
    if (!grace_first || m_stop.load(std::memory_order_acquire) || m_posts.load(std::memory_order_acquire) != nullptr) {
      return 0;  // the deadline, a stop or a post ended the spin: the next iteration handles it
    }
  }

  if (armed == async::Policy::BALANCED && until.has_value()) {
    const async::SteadyTime now = std::chrono::steady_clock::now();
    const async::SteadyTime block_until = now + (*until - now) * BALANCED_BLOCK_NUMERATOR / BALANCED_BLOCK_DENOMINATOR;
    if (const std::optional<std::size_t> delivered = block_and_poll(block_until); delivered.has_value()) {
      return *delivered;
    }
    return spin(until);
  }
  return block_and_poll(until).value_or(0);
}

/**
 * The block ended on an event. On the backend's readiness the poll runs here, so the iteration that waited for the
 * frame delivers it. On a wake or a post the backend is still drained: nothing is polled, and the next iteration
 * handles them.
 */
std::size_t Loop::poll_after_readiness() {
  if (m_backend == nullptr || m_backend_drained) {
    return 0;
  }
  return poll_backend();
}

/**
 * The backend arms its readiness first. When it reports frames that arrived before the arming, or a refused TX
 * wake-up still pending, there is no block and the caller polls again. A pending post or a stop skips the block too.
 * After the block a wake is drained, and a readiness is acknowledged and marks the backend as to be polled.
 * \param until the deadline, if any (a past one is a zero wait)
 * \throws `EnvironmentError` (`loop-descriptor`) when ppoll fails for a reason other than a signal.
 */
Loop::Blocked Loop::block(std::optional<async::SteadyTime> until) {
  if (m_backend != nullptr && m_backend->arm_readiness()) {
    m_backend_drained = false;
    return Blocked::POLL_AGAIN;
  }
  if (m_posts.load(std::memory_order_acquire) != nullptr || m_stop.load(std::memory_order_acquire)) {
    return Blocked::EVENT;
  }

  // The wake descriptor, and the backend's readiness descriptor when there is a backend.
  pollfd fds[2] = {{.fd = m_wake_fd, .events = POLLIN, .revents = 0}, {.fd = -1, .events = POLLIN, .revents = 0}};
  nfds_t count = 1;
  if (m_backend != nullptr) {
    fds[1].fd = m_readiness_fd;
    count = 2;
  }

  // The time left to the deadline. Without a deadline the null timeout blocks until an event.
  timespec wait_spec{};
  const timespec *timeout = nullptr;
  if (until.has_value()) {
    const auto left = std::max<std::int64_t>(
        0, std::chrono::duration_cast<std::chrono::nanoseconds>(*until - std::chrono::steady_clock::now()).count());
    wait_spec.tv_sec = static_cast<time_t>(left / NANOSECONDS_PER_SECOND);
    wait_spec.tv_nsec = static_cast<long>(left % NANOSECONDS_PER_SECOND);
    timeout = &wait_spec;
  }

  const int rc = ::ppoll(fds, count, timeout, nullptr);
  if (rc < 0) {
    if (errno == EINTR) {
      return Blocked::DEADLINE;
    }
    throw EnvironmentError(ErrorCode::LOOP_DESCRIPTOR, "loop: ppoll failed");
  }

  bool woke = false;
  if (fds[0].revents != 0) {
    std::uint64_t pending = 0;
    const ssize_t taken = ::read(m_wake_fd, &pending, sizeof(pending));
    static_cast<void>(taken);
    woke = true;
  }
  if (count == 2 && fds[1].revents != 0) {
    m_backend->acknowledge_readiness();
    m_backend_drained = false;  // the descriptor says so: the next iteration polls
    woke = true;
  }
  return woke ? Blocked::EVENT : Blocked::DEADLINE;
}

/**
 * An arming that asks for another poll and a readiness wake are polled alike. The arming asks for one after frames
 * that arrived before it on RDMA, or while a refused TX wake-up is pending on AF_XDP. When the poll delivered nothing
 * the loop blocks again, and the arming retries the wake-up. A step bounded by a timeout therefore returns at its
 * deadline, not at the first such arming. A program that works once per step would otherwise work once per refused
 * wake-up. Nor does the step return at a wake that delivered nothing, which a program would read as its timeout. Such
 * a wake is a foreign datagram on the UDP socket, or a send's own completion on a ring.
 * \return the frames delivered (0 on a post or a stop), or nothing when the deadline ended the wait
 */
std::optional<std::size_t> Loop::block_and_poll(std::optional<async::SteadyTime> until) {
  for (;;) {
    switch (block(until)) {
      case Blocked::DEADLINE: return std::nullopt;
      case Blocked::EVENT:
      case Blocked::POLL_AGAIN: break;
    }
    if (const std::size_t delivered = poll_after_readiness(); delivered > 0) {
      return delivered;
    }
    if (m_stop.load(std::memory_order_acquire) || m_posts.load(std::memory_order_acquire) != nullptr) {
      return 0;
    }
    if (until.has_value() && std::chrono::steady_clock::now() >= *until) {
      return std::nullopt;
    }
  }
}

/**
 * Serves the HIGH_THROUGHPUT wait, the BALANCED grace and the end of a BALANCED timer's wait.
 * \param until the deadline, if any; none spins until an event
 */
std::size_t Loop::spin(std::optional<async::SteadyTime> until) {
  for (;;) {
    if (m_stop.load(std::memory_order_acquire) || m_posts.load(std::memory_order_acquire) != nullptr) {
      return 0;
    }
    if (m_backend != nullptr) {
      const std::size_t delivered = poll_backend();
      if (delivered > 0) {
        return delivered;
      }
    }
    if (until.has_value() && std::chrono::steady_clock::now() >= *until) {
      return 0;
    }
  }
}

}  // namespace commpass::runtime
