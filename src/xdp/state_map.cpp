#include "xdp/state_map.h"

#include "xdp/gen/snippets.h"
#include "xdp/operations.h"

#include <unistd.h>
#include <utility>

/*
 * The state map's descriptor handling (layer 6, xdp): created through the generator's description, closed on reset.
 */

namespace commpass::xdp {

StateMap::StateMap(StateMap &&other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}

StateMap &StateMap::operator=(StateMap &&other) noexcept {
  if (this != &other) {
    reset();
    m_fd = std::exchange(other.m_fd, -1);
  }
  return *this;
}

StateMap::~StateMap() {
  reset();
}

void StateMap::create(std::size_t value_size) {
  reset();
  m_fd = operations::create_map(snippets::state_map(value_size, -1));
}

void StateMap::reset() noexcept {
  if (m_fd >= 0) {
    (void) ::close(m_fd);
    m_fd = -1;
  }
}

}  // namespace commpass::xdp
