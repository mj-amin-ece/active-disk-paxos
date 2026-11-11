#pragma once

#include "utils/types.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

/*
 * The big-endian scalar helpers of the wire (layer 2, net): an unsigned integer written at an offset of a byte span,
 * most significant byte first, and read back. The discovery record's blob ids (`src/system/record.cpp`), the RDMA arena
 * geometry blob and the AF_XDP queue mask (the backends' capability hooks) use them. So the byte order of every blob is
 * written in one place. A caller gives an offset that leaves room for the value: the span is not checked here.
 */

namespace commpass::net::wire {

/** Writes `value` at `offset` of `out`, most significant byte first. The span holds `offset + sizeof(T)` bytes. */
template<std::unsigned_integral T>
constexpr void put(std::span<std::uint8_t> out, std::size_t offset, T value) noexcept {
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    // The byte `i` places from the top: the value shifted down by the bytes below it.
    out[offset + i] = static_cast<std::uint8_t>(value >> (utils::BITS_PER_BYTE * (sizeof(T) - 1 - i)));
  }
}

/** The `T` at `offset` of `bytes`, read most significant byte first. The span holds `offset + sizeof(T)` bytes. */
template<std::unsigned_integral T>
[[nodiscard]] constexpr T get(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  T value = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    // Each byte moves up by one byte's worth of bits as the next arrives.
    value = static_cast<T>((value << utils::BITS_PER_BYTE) | bytes[offset + i]);
  }
  return value;
}

/** \see put */
constexpr void put_u16(std::span<std::uint8_t> out, std::size_t offset, std::uint16_t value) noexcept {
  put<std::uint16_t>(out, offset, value);
}

/** \see put */
constexpr void put_u32(std::span<std::uint8_t> out, std::size_t offset, std::uint32_t value) noexcept {
  put<std::uint32_t>(out, offset, value);
}

/** \see put */
constexpr void put_u64(std::span<std::uint8_t> out, std::size_t offset, std::uint64_t value) noexcept {
  put<std::uint64_t>(out, offset, value);
}

/** \see get */
[[nodiscard]] constexpr std::uint16_t get_u16(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  return get<std::uint16_t>(bytes, offset);
}

/** \see get */
[[nodiscard]] constexpr std::uint32_t get_u32(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  return get<std::uint32_t>(bytes, offset);
}

/** \see get */
[[nodiscard]] constexpr std::uint64_t get_u64(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
  return get<std::uint64_t>(bytes, offset);
}

}  // namespace commpass::net::wire
