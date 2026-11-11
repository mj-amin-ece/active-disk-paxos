#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

/*
 * The send fan-out's count (layer 7, backends/rdma): how many completions a broadcast's slot still owes before the
 * backend may release it. One count per SEND slot and one per RECEIVE slot (a re-sent received frame is broadcast
 * through the same loop). Pure bookkeeping; `backend.cpp` arms it before the posts and asks at each completion.
 */

namespace commpass::backends::rdma {

/**
 * How many completions an arena slot still owes before it may be released.
 *
 * A broadcast posts one work request per remote, every one carrying the same slot index in its wr_id. So the send
 * completion queue delivers one completion per remote for one slot. Releasing the slot at the first would release it
 * again at the second. `arm()` before posting; `completed()` on each completion returns true exactly once, on the
 * last. An unarmed slot owes one completion: a plain send needs no arming.
 */
class SendFanout {
 private:
  std::vector<std::uint16_t> m_pending;

 public:
  /** One count per slot of the area, all zero: an unarmed slot owes one completion. */
  explicit SendFanout(std::size_t slots) : m_pending(slots, 0) {}

  /** Before the posts: `slot` owes `completions` completions (the posts the device accepted; 0 when none did). Throws
   * `std::out_of_range` past the area. */
  void arm(std::size_t slot, std::uint16_t completions) { m_pending.at(slot) = completions; }

  /** One completion of `slot` arrived: true exactly once, on the last one owed. Throws `std::out_of_range` past the
   * area. */
  [[nodiscard]] bool completed(std::size_t slot) {
    std::uint16_t &pending = m_pending.at(slot);
    if (pending <= 1) {
      pending = 0;
      return true;
    }
    --pending;
    return false;
  }

  /** How many completions `slot` still owes (the tests of the refusal path read it). */
  [[nodiscard]] std::uint16_t pending(std::size_t slot) const { return m_pending.at(slot); }
};

}  // namespace commpass::backends::rdma
