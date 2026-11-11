#include "xdp/quorum_handle.h"

#include "utils/error.h"
#include "xdp/programs/dispatcher.h"
#include "xdp/programs/subprogs/quorum.h"

/*
 * The operations of the kernel-side quorum handle (layer 6, xdp): the validity check by the slot's generation, then
 * the program's mapping; the removal through the dispatcher.
 */

namespace commpass::xdp {

bool QuorumHandle::valid() const noexcept {
  return m_dispatcher != nullptr && m_dispatcher->holds(m_slot, m_generation);
}

Quorum &QuorumHandle::quorum() const {
  if (m_dispatcher == nullptr) {
    throw LogicError(
        ErrorCode::STALE_QUORUM_HANDLE,
        "quorum handle: a default-constructed handle names no kernel-side quorum (take the one quorum_kernel() returned)");
  }
  if (!m_dispatcher->holds(m_slot, m_generation)) {
    throw LogicError(ErrorCode::STALE_QUORUM_HANDLE, "quorum handle: the quorum was removed (the handle is stale)");
  }
  return m_dispatcher->program_at<Quorum>(m_slot);
}

void QuorumHandle::reset() {
  quorum().reset_rounds();
}

std::uint8_t QuorumHandle::tally(std::uint64_t key) const {
  return quorum().tally(key);
}

void QuorumHandle::remove() {
  (void) quorum();  // the validity check
  m_dispatcher->remove(m_slot);
}

}  // namespace commpass::xdp
