#pragma once

#include "utils/error.h"

#include <algorithm>
#include <cstddef>

/*
 * The common surface of the buffers (layer 1, mem): `data()` and `size()` as the three buffer types implement them. On
 * top of those, the typed reads, the containment checks and the iteration every buffer gets for free. The concrete
 * buffers (`view_buffer.h`, `owned_buffer.h`, `fixed_buffer.h`) are what the backends and the arena hold.
 */

namespace commpass::mem {

/**
 * The base of every buffer: a contiguous run of `Type` elements reached through `data()` and `size()`, which the
 * concrete buffers provide. Everything else here is written over those two. Not meant to be used on its own.
 * \tparam Type the element type (`uint8_t` for every buffer of the library)
 */
template<typename Type>
class BaseBuffer {
 public:
  using value_type = Type;
  using pointer = value_type *;
  using const_pointer = const value_type *;
  using reference = value_type &;
  using const_reference = const value_type &;

  /** A raw pointer is a contiguous iterator: `begin()` and `end()` are the buffer's bounds. */
  using iterator = pointer;
  using const_iterator = const_pointer;

  virtual ~BaseBuffer() = default;

  /** The first element. */
  [[nodiscard]] virtual pointer data() = 0;

  /** The first element, read-only. */
  [[nodiscard]] virtual const_pointer data() const = 0;

  /** How many elements the buffer holds. */
  [[nodiscard]] virtual std::size_t size() const = 0;

  /**
   * The `T` that starts `offset` bytes into the buffer, as a reference into the buffer's own memory.
   * \tparam T the type to read; `offset + sizeof(T)` must fit the buffer.
   * \throws `LogicError` (`out-of-range`) when it does not.
   */
  template<typename T>
  [[nodiscard]] T &get(std::size_t offset = 0) {
    if (offset + sizeof(T) > size()) {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "Buffer out of range");
    }
    return *reinterpret_cast<T *>(data() + offset);
  }

  /**
   * The `T` that starts `offset` bytes into the buffer, read-only. \see get
   * \throws `LogicError` (`out-of-range`) when `offset + sizeof(T)` does not fit the buffer.
   */
  template<typename T>
  [[nodiscard]] const T &get(std::size_t offset = 0) const {
    if (offset + sizeof(T) > size()) {
      throw LogicError(ErrorCode::OUT_OF_RANGE, "Buffer out of range");
    }
    return *reinterpret_cast<const T *>(data() + offset);
  }

  /** Whether `other` lies entirely inside this buffer's memory. \see in */
  [[nodiscard]] bool contains(const BaseBuffer &other) const {
    return data() <= other.data() && other.data() + other.size() <= data() + size();
  }

  /** Whether this buffer lies entirely inside `other`'s memory: the opposite of `contains`. */
  [[nodiscard]] bool in(const BaseBuffer &other) const { return other.contains(*this); }

  /** The element at `index`, unchecked: the caller keeps `index < size()`. */
  [[nodiscard]] value_type &operator[](std::size_t index) { return data()[index]; }

  /** The element at `index`, read-only and unchecked. */
  [[nodiscard]] const value_type &operator[](std::size_t index) const { return data()[index]; }

  /** The first element, as an iterator. */
  [[nodiscard]] iterator begin() { return data(); }

  /** The first element, as a read-only iterator. */
  [[nodiscard]] const_iterator begin() const { return data(); }

  /** One past the last element. */
  [[nodiscard]] iterator end() { return data() + size(); }

  /** One past the last element, read-only. */
  [[nodiscard]] const_iterator end() const { return data() + size(); }

  /** Every element set to zero. */
  void zero() { std::fill(data(), data() + size(), 0); }
};

}  // namespace commpass::mem
