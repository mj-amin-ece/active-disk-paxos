#pragma once

#include "mem/buffer/base_buffer.h"

#include <cstdint>
#include <span>
#include <vector>

/*
 * A buffer that owns nothing (layer 1, mem): a pointer and a length over memory someone else owns, which must
 * outlive the view. The arena hands out views of its slots, a frame is a view into a backend's memory, and
 * `slice` and `split` carve views out of views.
 */

namespace commpass::mem {

/**
 * A view over a contiguous memory area: no ownership, no lifetime of its own. The memory must outlive the view.
 * Copying is moving (a span), so both are the defaults.
 */
class ViewBuffer : public BaseBuffer<std::uint8_t> {
 public:
  using value_type = std::uint8_t;
  using pointer = value_type *;
  using const_pointer = const value_type *;

 protected:
  /** The area viewed. */
  std::span<value_type> m_span;

  /** An empty view: protected, so a user does not build one by accident; a derived type may. */
  ViewBuffer() = default;

 public:
  /** A view of `size` bytes starting at `data`. Inline, as the accessors: a frame's path builds a few views per
   * message. */
  ViewBuffer(pointer data, std::size_t size) : m_span(data, size) {}

  /** A view of the span's bytes. */
  explicit ViewBuffer(std::span<value_type> span) : m_span(span) {}

  ViewBuffer(const ViewBuffer &other) = default;
  ViewBuffer(ViewBuffer &&other) noexcept = default;
  ViewBuffer &operator=(const ViewBuffer &other) = default;
  ViewBuffer &operator=(ViewBuffer &&other) noexcept = default;
  ~ViewBuffer() override = default;

  /** The bytes of one object, as a view (a header struct to send as it is). The object must outlive the view. */
  template<typename T>
  static ViewBuffer from(T *object) {
    return ViewBuffer(reinterpret_cast<std::uint8_t *>(object), sizeof(T));
  }

  // The accessors are final and inline, the slice inline. A frame's path builds a few views per message, and a
  // call on a view devirtualises instead of going through the base's table. A packet derives from the view and
  // keeps them.

  /** The first byte of the area viewed. */
  [[nodiscard]] pointer data() final { return m_span.data(); }

  /** The first byte of the area viewed, read-only. */
  [[nodiscard]] const_pointer data() const final { return m_span.data(); }

  /** The bytes viewed. */
  [[nodiscard]] std::size_t size() const final { return m_span.size(); }

  /**
   * A view of `length` bytes starting `offset` bytes into this view: the same memory, no copy.
   * \throws `LogicError` (`out-of-range`) when the range reaches past the end of this view (the message names the
   * range and the size).
   */
  [[nodiscard]] ViewBuffer slice(std::size_t offset, std::size_t length) const {
    if (offset > m_span.size() || length > m_span.size() - offset) [[unlikely]] {
      refuse_slice(offset, length);
    }
    return ViewBuffer(m_span.subspan(offset, length));
  }

  /**
   * This view cut into `splits` consecutive views of equal size; when the size does not divide, the first
   * `size % splits` parts hold one byte more. How the arena cuts an area into its slots.
   * \throws `LogicError` (`bad-argument`) when `splits` is 0: the split would divide by zero.
   */
  std::vector<ViewBuffer> split(std::size_t splits) const;

 private:
  /**
   * Refuse the slice, out of line: the message names the range and the size.
   * \throws `LogicError` (`out-of-range`) when called: `slice` found the range past the view.
   */
  [[noreturn]] void refuse_slice(std::size_t offset, std::size_t length) const;
};

}  // namespace commpass::mem
