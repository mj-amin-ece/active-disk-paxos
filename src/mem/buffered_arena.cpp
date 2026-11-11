#include "mem/buffered_arena.h"

#include "utils/error.h"

#include <cstdint>

/*
 * The arena's out-of-line parts (layer 1, mem). They allocate the page-aligned block, look a slot up by its byte
 * offset and cut an area into its slots. The header holds the free lists and the accessors.
 */

namespace commpass::mem {

std::uint8_t *BufferedArena::allocate_page_aligned(std::size_t bytes) {
  auto *buffer = static_cast<std::uint8_t *>(memalign(sysconf(_SC_PAGE_SIZE), bytes));
  if (buffer == nullptr) {
    throw EnvironmentError(ErrorCode::ALLOCATION, "Failed to allocate buffer");
  }
  memset(buffer, 0, bytes);
  return buffer;
}

bool BufferedArena::is_valid(const mem::ViewBuffer &buffer) const {
  return buffer.in(m_total_buffer);
}

std::pair<BufferedArena::BufferType, std::size_t> BufferedArena::find_buffer(const mem::ViewBuffer &buffer) const {
  if (!is_valid(buffer)) {
    throw LogicError(ErrorCode::FOREIGN_BUFFER, "Buffer is not part of this arena");
  }
  const std::ptrdiff_t bytes = buffer.data() - m_total_buffer.data();
  if (bytes % static_cast<std::ptrdiff_t>(m_stride) != 0) {
    throw LogicError(ErrorCode::FOREIGN_BUFFER, "Buffer not aligned");
  }
  const auto slot = static_cast<std::size_t>(bytes) / m_stride;

  // The areas are contiguous and in BufferType order: the first whose range holds the slot is the one returned.
  // Nothing divides by one pool's size, so the pools may differ.
  for (std::size_t area = 0; area < m_areas.size(); ++area) {
    const ArenaArea &pool = m_areas[area];
    if (slot < pool.first + pool.buffers.size()) {
      return {static_cast<BufferType>(area), slot - pool.first};
    }
  }
  throw LogicError(ErrorCode::FOREIGN_BUFFER, "Buffer is not part of this arena");
}

std::vector<mem::ViewBuffer> BufferedArena::slots_from(std::size_t slots, std::size_t first_slot) {
  if (slots == 0) {
    return {};  // an empty area: a pool of zero slots is legal
  }
  // Each view is the slot's usable bytes; the slots are a stride apart, and the padding keeps each on a cache line.
  std::vector<mem::ViewBuffer> views;
  views.reserve(slots);
  for (std::size_t slot = 0; slot < slots; ++slot) {
    views.push_back(m_total_buffer.slice((first_slot + slot) * m_stride, m_geometry.slot_bytes));
  }
  return views;
}
}  // namespace commpass::mem
