#pragma once

#include "utils/fnv.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

/*
 * A payload type's tag (layer 5, meta): the 16-bit hash of the type's name as the compiler spells it, computed at
 * compile time. The frame header carries it and the routine table matches on it: `send<T>` writes it, the receive path
 * reads it, and the DSL's fields carry it for their class.
 */

namespace commpass::meta {

/**
 * A type's name as the compiler spells it, at compile time: the text between `T = ` and the closing `]` of this
 * function's signature (g++'s format, the pinned toolchain). Every node of a cluster runs one tree built by one
 * compiler, so the name, and the tag below, agree cluster-wide.
 */
template<typename T>
[[nodiscard]] constexpr std::string_view type_name() noexcept {
  constexpr std::string_view signature = __PRETTY_FUNCTION__;
  constexpr std::string_view marker = "T = ";
  const std::size_t start = signature.find(marker) + marker.size();
  const std::size_t end = signature.find_first_of(";]", start);
  return signature.substr(start, end - start);
}

inline constexpr unsigned HALF_WORD_BITS = 16;
inline constexpr std::uint32_t HALF_WORD_MASK = 0xFFFFU;

/**
 * FNV-1a over `text` (`utils::fnv1a_32`), 32 bits folded to 16: the 32-bit result's high half xor-ed with its low
 * half (the xor-folding the FNV authors recommend for a narrower hash).
 */
[[nodiscard]] constexpr std::uint16_t fnv16(std::string_view text) noexcept {
  const std::uint32_t hash = utils::fnv1a_32(text);
  return static_cast<std::uint16_t>((hash >> HALF_WORD_BITS) ^ (hash & HALF_WORD_MASK));
}

/**
 * The payload tag of a type: the frame header's `tag` field, written by `send<T>` and matched by the routine table.
 * Specialise it to pin a tag by hand (two types whose names collide, or a wire format shared with a program outside
 * this tree).
 */
template<typename T>
struct payload_tag {
  static constexpr std::uint16_t value = fnv16(type_name<T>());
};

/** The tag of `T`, cv and references stripped: `payload_tag<T>::value`. */
template<typename T>
[[nodiscard]] constexpr std::uint16_t tag_of() noexcept {
  return payload_tag<std::remove_cvref_t<T>>::value;
}

}  // namespace commpass::meta
