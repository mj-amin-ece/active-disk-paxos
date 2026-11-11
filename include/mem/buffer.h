#pragma once

#include "mem/buffer/fixed_buffer.h"
#include "mem/buffer/owned_buffer.h"
#include "mem/buffer/view_buffer.h"

#include <cstdint>
#include <iterator>

/*
 * The buffers' umbrella (layer 1, mem): the three buffer types and the `Buffer` concept the templates above them
 * (the frames, the packets, the arena) are written against. Include this, not the three headers, to get a buffer.
 */

namespace commpass::mem {

/**
 * What a buffer is to the code above this layer: an element type, its pointer types, and `data()` and `size()`
 * convertible to them. The three concrete buffers satisfy it (asserted below), as does anything shaped like them.
 */
template<typename T>
concept Buffer = requires(T buffer, std::size_t offset) {
  typename T::value_type;
  typename T::pointer;
  typename T::const_pointer;
  { buffer.data() } -> std::convertible_to<typename T::pointer>;
  { buffer.data() } -> std::convertible_to<typename T::const_pointer>;
  { buffer.size() } -> std::convertible_to<std::size_t>;
};

// The iterators are raw pointers, hence contiguous iterators.
static_assert(std::contiguous_iterator<BaseBuffer<std::uint8_t>::iterator>);
static_assert(std::contiguous_iterator<BaseBuffer<std::uint8_t>::const_iterator>);

// The three concrete buffers satisfy the concept (a fixed buffer of any size: one byte here).
static_assert(Buffer<ViewBuffer>);
static_assert(Buffer<OwnedBuffer>);
static_assert(Buffer<FixedBuffer<1>>);

}  // namespace commpass::mem
