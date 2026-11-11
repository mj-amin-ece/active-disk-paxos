#pragma once
// The two decision rules of the clean failure detectors: the uKharon ring detector's freeze rule (c_ufd_two_sided.cpp)
// and the FiDe detector's per-peer timeout window (c_fide_multicast.cpp). The two one-sided programs spell their rule
// in place. A rule decides on what a program observed: a counter received, a heartbeat's arrival time. The programs
// count a false positive where a detector would suspect, so a steady run yields the FP rate. The rules are the same
// either way.

#include <algorithm>
#include <cstdint>

namespace cfd {

/** The ring state: our counter, the predecessor's, and its snapshot at the last check (each field has one writer). */
struct Ring {
  std::uint64_t my_heartbeat{0};
  std::uint64_t predecessor_heartbeat{0};
  std::uint64_t predecessor_heartbeat_previous{0};
};

/** Applies the freeze rule: returns true (suspect) when the predecessor's counter did not advance since the last
 * check, and snapshots the counter otherwise. */
inline bool predecessor_frozen(Ring &ring) noexcept {
  if (ring.predecessor_heartbeat == ring.predecessor_heartbeat_previous) {
    return true;
  }
  ring.predecessor_heartbeat_previous = ring.predecessor_heartbeat;
  return false;
}

/**
 * Applies the window rule: counts the full timeouts elapsed since the later of the peer's last heartbeat and the end
 * of the last window counted. Each one is a false positive. `window_end` advances past them, so a longer silence
 * counts as several, and a fresh heartbeat re-arms from its arrival.
 * \return the full timeouts counted
 */
inline std::uint64_t windows_elapsed(std::int64_t last_heartbeat_ns, std::int64_t now_ns, std::int64_t timeout_ns,
                                     std::int64_t &window_end) noexcept {
  std::uint64_t count = 0;
  std::int64_t armed = std::max(last_heartbeat_ns, window_end);
  while (now_ns - armed >= timeout_ns) {
    ++count;
    armed += timeout_ns;
    window_end = armed;
  }
  return count;
}

}  // namespace cfd
