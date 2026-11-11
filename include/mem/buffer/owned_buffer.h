#pragma once

#include "mem/buffer/view_buffer.h"

#include <cstdint>
#include <memory>

/*
 * A buffer that owns its memory (layer 1, mem). It is allocated with `new[]` or an allocator of the caller's (the
 * arena's page-aligned one), freed when the buffer dies, moved but never copied by accident. The arena's whole block is
 * one, and so is the copy a program takes of a received packet (`OwnedBuffer::copy`). The library itself copies no
 * frame.
 */

namespace commpass::mem {

/** Frees the default allocation: `delete[]` of the bytes. */
inline static void default_deallocator(void *memory) {
  delete[] static_cast<std::uint8_t *>(memory);
}

/** Allocates `size` bytes the default way: `new uint8_t[size]`. */
inline static std::uint8_t *default_allocator(std::size_t size) {
  return new std::uint8_t[size];
}

/**
 * A buffer that owns a contiguous memory area and frees it when destroyed (a `std::unique_ptr` with the
 * deallocator the memory came with). Movable; copying is explicit (`copy`), so no buffer is duplicated by accident.
 */
class OwnedBuffer : public BaseBuffer<std::uint8_t> {
 public:
  using value_type = std::uint8_t;
  using pointer = value_type *;
  using const_pointer = const value_type *;

  /** Plain functions, not std::function: `free` and the default deallocator are all a buffer ever needs. */
  using Allocator = pointer (*)(std::size_t);
  using Deallocator = void (*)(void *);

 protected:
  /** The memory, freed by its deallocator when the buffer dies. */
  std::unique_ptr<value_type[], Deallocator> m_data;

  /** The number of bytes. */
  std::size_t m_size;

 public:
  /** No empty buffer: a null data pointer would be a dereference waiting to happen. */
  OwnedBuffer() = delete;

  /**
   * `size` bytes from the default allocator (`new[]`), uninitialised.
   * Throws `std::bad_alloc`, the allocator's own, when the allocation fails.
   */
  explicit OwnedBuffer(std::size_t size);

  /**
   * `size` bytes from `allocator`, freed by `deallocator`: how the arena gets page-aligned memory (`memalign`
   * and `free`).
   */
  explicit OwnedBuffer(std::size_t size, Allocator allocator, Deallocator deallocator)
      : m_data(allocator(size), deallocator), m_size(size) {}

  /**
   * Takes ownership of `size` bytes at `data`, which must have come from `new[]`: the buffer frees them. Any other
   * pointer to them is invalid once the buffer dies.
   */
  OwnedBuffer(pointer data, std::size_t size);

  /** No implicit copy: a duplicate is an allocation and a copy, so the caller asks for one with `copy`. */
  OwnedBuffer(const OwnedBuffer &other) = delete;

  /** Takes the other buffer's memory. The other keeps its size but owns nothing: it must not be read again. */
  OwnedBuffer(OwnedBuffer &&other) noexcept;
  ~OwnedBuffer() override = default;

  [[nodiscard]] pointer data() override;
  [[nodiscard]] const_pointer data() const override;
  [[nodiscard]] std::size_t size() const override;

  /** Copies `buffer`'s bytes into a new owned buffer (any buffer type). */
  static OwnedBuffer copy(const BaseBuffer &buffer);

  /**
   * A view of `size` bytes starting `offset` bytes in: the same memory, valid while this buffer lives.
   * \throws `LogicError` (`out-of-range`) when the range runs past the buffer.
   */
  ViewBuffer slice(std::size_t offset, std::size_t size);

  /** A view of the whole buffer, for the functions that take a `ViewBuffer`; ownership stays here. */
  ViewBuffer as_ref();
};

}  // namespace commpass::mem
