#include "net/frame.h"

#include "utils/logger.h"

/*
 * The held frame's release (layer 2, net): the slot back to its owner once, through `SlotOwner::release`, or a
 * WARNING when the owner's liveness token says the backend is gone. Out of line so the token's read stays out of
 * every Held destructor's inlining. A release build's analysis of an `std::optional<Held>` reset otherwise sees it as
 * a read of a dead object.
 */

namespace commpass::net {

void Held::release_now() noexcept {
  if (m_owner == nullptr) {
    return;
  }
  if (owner_alive()) {
    m_owner->release(m_slot);
  } else {
    Logger::get().warning(
        "frame: a held frame's slot {} outlived its backend: not released (drop a net::Held before the instance)",
        m_slot);
  }
  m_owner = nullptr;
}

}  // namespace commpass::net
