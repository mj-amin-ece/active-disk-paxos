#pragma once

#include "runtime/async/types.h"

#include <cstdint>

/*
 * The timer handle (layer 8, runtime): what `cron` and `timeout` return, a value naming one entry of the loop's
 * timer table. Through it a program arms, resets, stops and reads its timer. From the loop thread the operations
 * apply at once; from another thread the mutations post themselves to the loop and the reads take the entry's
 * atomics. The loop (`runtime/loop.h`) owns the entries and implements the operations.
 */

namespace commpass::runtime {
class Loop;

namespace detail {
struct Timer;
}
}  // namespace commpass::runtime

namespace commpass::async {

/**
 * A timer of the instance's loop, by value: what `Commpass::cron` and `Commpass::timeout` return. The entry it
 * names lives as long as the instance; a handle must not outlive its `Commpass`. From the loop thread, or while no
 * thread has yet run or stepped it, the methods apply at once. From another thread while the loop runs, `arm`,
 * `reset` and `stop` post themselves to the loop, and `armed` / `elapsed` read the entry's atomics. A
 * default-constructed handle names no timer: every operation throws `LogicError` (`stale-timer-handle`); `valid()`
 * says so without one.
 */
class TimerHandle {
 public:
  TimerHandle() = default;

  /** Arm, or arm again: the timer fires once after `after` (a timeout) or every `after` (a cron). */
  void arm(Duration after);

  /** Arm again with the last duration, whether or not it has fired (a timeout's second life). */
  void reset();

  /** Disarm; the entry stays, `reset()` brings it back. */
  void stop();

  /** Whether the timer is armed (a cron until stopped; a timeout until it fires or is stopped). Any thread. */
  [[nodiscard]] bool armed() const;

  /** Since the last `arm` / `reset` (the entry's creation for a timer never re-armed). Any thread. */
  [[nodiscard]] Duration elapsed() const;

  /** Whether this handle names a timer at all (false for a default-constructed one). */
  [[nodiscard]] bool valid() const noexcept { return m_loop != nullptr; }

 private:
  friend class runtime::Loop;

  TimerHandle(runtime::Loop *loop, runtime::detail::Timer *timer, std::uint32_t id)
      : m_loop(loop), m_timer(timer), m_id(id) {}

  /** Check that the handle names a timer. \throws `LogicError` (`stale-timer-handle`) when the handle is
   * default-constructed. */
  void require_valid() const;

  runtime::Loop *m_loop{nullptr};
  runtime::detail::Timer *m_timer{nullptr};  ///< the entry: a deque element, so it never relocates
  std::uint32_t m_id{0};
};

}  // namespace commpass::async
