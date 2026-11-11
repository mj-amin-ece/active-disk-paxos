#include "mem/buffer.h"

#include "utils/error.h"

#include <fmt/format.h>
#include <stdexcept>
#include <vector>

/*
 * The out-of-line parts of the view and the owned buffer (layer 1, mem): the checked slice, the split into equal
 * parts, an owned buffer's allocation, move and copy.
 */

namespace commpass::mem {

// An unchecked subspan past the end would hand out memory past the slot. The range is checked in `slice`, once,
// for every caller, and refused here, out of the inline path.
void ViewBuffer::refuse_slice(std::size_t offset, std::size_t length) const {
  throw LogicError(
      ErrorCode::OUT_OF_RANGE,
      fmt::format("ViewBuffer::slice: [{}, {}) outside the {}-byte view", offset, offset + length, size()));
}

std::vector<ViewBuffer> ViewBuffer::split(std::size_t splits) const {
  if (splits == 0) {
    throw LogicError(ErrorCode::BAD_ARGUMENT, "ViewBuffer::split: a view cannot be split into zero parts");
  }
  std::vector<ViewBuffer> result;
  const std::size_t modulo = size() % splits;
  const std::size_t split_size = size() / splits;
  std::size_t offset = 0;
  for (std::size_t i = 0; i < splits; i++) {
    std::size_t part_size = split_size;
    if (i < modulo) {
      part_size++;  // the remainder, one byte to each of the first parts
    }
    result.push_back(slice(offset, part_size));
    offset += part_size;
  }
  return result;
}

OwnedBuffer::OwnedBuffer(std::size_t size) : OwnedBuffer(default_allocator(size), size) {}

OwnedBuffer::OwnedBuffer(pointer data, std::size_t size) : m_data(data, default_deallocator), m_size(size) {}

OwnedBuffer::OwnedBuffer(OwnedBuffer &&other) noexcept : m_data(std::move(other.m_data)), m_size(other.m_size) {}

[[nodiscard]] OwnedBuffer::pointer OwnedBuffer::data() {
  return m_data.get();
}

[[nodiscard]] OwnedBuffer::const_pointer OwnedBuffer::data() const {
  return m_data.get();
}

[[nodiscard]] std::size_t OwnedBuffer::size() const {
  return m_size;
}

OwnedBuffer OwnedBuffer::copy(const BaseBuffer &buffer) {
  OwnedBuffer copy(buffer.size());
  std::copy(buffer.data(), buffer.data() + buffer.size(), copy.data());
  return copy;
}

ViewBuffer OwnedBuffer::slice(std::size_t offset, std::size_t size) {
  if (offset + size > m_size) {
    throw LogicError(ErrorCode::OUT_OF_RANGE, "Buffer out of range");
  }
  return {data() + offset, size};
}

ViewBuffer OwnedBuffer::as_ref() {
  return slice(0, size());
}

}  // namespace commpass::mem
