#include "system/nic/feature.h"

#include "utils/error.h"

/*
 * A feature's accessors and its place in ethtool's bitmap (layer 3, system).
 */

namespace commpass::system::nic {

Feature::Feature(bool active, bool available, int ethtool_index)
    : m_active(active), m_available(available), m_index(ethtool_index) {}

bool Feature::active() const noexcept {
  return m_active;
}

void Feature::set_active(bool active) noexcept {
  m_active = active;
}

bool Feature::available() const noexcept {
  return m_available;
}

int Feature::index() const noexcept {
  return m_index;
}

Feature::Bit Feature::bit() const noexcept {
  return {.block = m_index / BITS_PER_FEATURE_BLOCK, .mask = 1U << (m_index % BITS_PER_FEATURE_BLOCK)};
}

[[nodiscard]] std::string_view Feature::Type::to_string() const {
  if (m_value == NTUPLE_FILTERS) {
    return "rx-ntuple-filter";
  }
  throw LogicError(ErrorCode::INTERNAL, "Unknown feature type");
}

}  // namespace commpass::system::nic
