#pragma once

#include "mem/buffer/base_buffer.h"
#include "mem/buffer/view_buffer.h"
#include "utils/error.h"

#include <cstdint>

/*
 * A buffer of a size known at compile time (layer 1, mem). The bytes live inside the object, so a fixed buffer on the
 * stack or in a member costs no allocation.
 */

namespace commpass::mem {

/**
 * A buffer of `Size` bytes held inside the object (a C array, zeroed at construction), copied and moved as a
 * value. The size is the type's and cannot change.
 * \tparam Size the number of bytes
 */
template<std::size_t Size>
class FixedBuffer : public BaseBuffer<std::uint8_t> {
 public:
  using value_type = std::uint8_t;
  using pointer = value_type *;
  using const_pointer = const value_type *;

 private:
  // The bytes themselves, inside the object.
  value_type m_data[Size]{0};

 public:
  [[nodiscard]] pointer data() override { return m_data; }

  [[nodiscard]] const_pointer data() const override { return m_data; }

  [[nodiscard]] std::size_t size() const override { return Size; }

  /**
   * A view of `size` bytes starting `offset` bytes in: the same memory, no copy, valid while this buffer lives.
   * \throws `LogicError` (`out-of-range`) when the range runs past the buffer.
   */
  [[nodiscard]] ViewBuffer slice(std::size_t offset, std::size_t size) {
    if (offset + size > Size) {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "Buffer out of range");
    }
    return ViewBuffer(m_data + offset, size);
  }
};

}  // namespace commpass::mem
