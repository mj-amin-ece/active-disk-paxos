#pragma once
#include <cstdint>

/*
 * A fixture of the bit-operation check: every operation here is explained, so the check finds nothing.
 */

/** Packs an operation's kind in the high 32 bits of the completion's user data and the slot index in the low 32. */
inline std::uint64_t user_data(std::uint32_t kind, std::uint32_t index) { return (static_cast<std::uint64_t>(kind) << 32U) | index; }

inline std::uint32_t low_byte(std::uint32_t word) {
  return word & 0xFFU;  // the lowest byte: the frame's flag field
}

inline std::uint32_t with_flag(std::uint32_t word, std::uint32_t flag) {
  // The flag bit set, the rest of the word kept.
  return word | flag;
}

inline std::size_t scratch_offset(std::size_t rank, std::size_t value_size) { return rank * 2 * value_size; }
