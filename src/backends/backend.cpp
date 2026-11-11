#include "backends/backend.h"

#include "utils/logger.h"

#include <thread>

/*
 * The backend contract's shared half (layer 7, backends): the release a `net::Held` makes, honoured on the
 * delivering thread and counted from any other. The frame's construction and the flag read after the callback are
 * inline in the header, on the hot path.
 */

namespace commpass::backends {

void Backend::release(std::size_t slot) noexcept {
  if (!m_delivering_thread_known || std::this_thread::get_id() != m_delivering_thread) {
    ++m_stats.leaked_releases;
    Logger::get().warning(
        "backend: a held frame's slot {} was released from a thread other than the loop's: not released, counted (drop a net::Held on the loop thread)",
        slot);
    return;
  }
  --m_held;
  if (slot < m_held_slots.size()) {
    m_held_slots[slot] = 0;
  }
  release_slot(slot);
}

}  // namespace commpass::backends
