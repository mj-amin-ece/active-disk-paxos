#include "runtime/async/timer_handle.h"

#include "runtime/loop.h"
#include "utils/error.h"

#include <chrono>

/*
 * The handle's operations (layer 8, runtime). Each checks that the handle names a timer. A mutation then hands the
 * entry to the loop, and a query reads the entry's atomics.
 */

namespace commpass::async {

void TimerHandle::require_valid() const {
  if (m_loop == nullptr || m_timer == nullptr) {
    throw LogicError(
        ErrorCode::STALE_TIMER_HANDLE,
        "timer handle: a default-constructed handle names no timer (take the one cron() or timeout() returned)");
  }
}

void TimerHandle::arm(Duration after) {
  require_valid();
  m_loop->arm_timer(*m_timer, m_id, after);
}

void TimerHandle::reset() {
  require_valid();
  m_loop->reset_timer(*m_timer, m_id);
}

void TimerHandle::stop() {
  require_valid();
  m_loop->stop_timer(*m_timer, m_id);
}

bool TimerHandle::armed() const {
  require_valid();
  return m_timer->armed.load(std::memory_order_acquire);
}

Duration TimerHandle::elapsed() const {
  require_valid();
  const auto now =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  return std::chrono::nanoseconds(now - m_timer->armed_at_ns.load(std::memory_order_acquire));
}

}  // namespace commpass::async
