#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

/*
 * Small type helpers the packet headers, the DSL and the routines lean on (layer 1, utils). A transparent wrapper
 * (`is_transparent_v`), a member's byte offset measured on an object (`offset_of`), a type carried as a value
 * (`TypeTag`), and what counts as a bool (`is_bool`). Nothing here knows the network or the kernel.
 */

namespace commpass::utils {

/**
 * Whether `T` wraps `Inner` transparently: a standard-layout type of the same size, so a `T` may be read as the
 * `Inner` it covers (`net::EthernetHeader` over `struct ethhdr`).
 */
template<typename T, typename Inner>
concept is_transparent_v = std::is_standard_layout_v<T> && sizeof(T) == sizeof(Inner);

/**
 * The byte offset of `field` in `Class`, measured on a real object: the null-pointer form is undefined
 * behaviour. The DSL's packet and state types are aggregates, hence default-constructible. Not `constexpr`: it
 * reads an object's address.
 */
template<typename Class, typename Member>
  requires std::is_default_constructible_v<Class>
[[nodiscard]] std::size_t offset_of(Member Class::*field) {
  const Class object{};
  // The two addresses as integers: the difference of pointers is defined only inside one array.
  const auto base = reinterpret_cast<std::uintptr_t>(std::addressof(object));
  const auto member = reinterpret_cast<std::uintptr_t>(std::addressof(object.*field));
  return member - base;
}

/** The bits in a byte: a member's width in bits is its size times this (`meta/expression.h`), a bitmap of n bits
 * takes ceil(n / 8) bytes (`xdp/gen/snippets.h`). */
inline constexpr std::size_t BITS_PER_BYTE = 8;

/** A type carried as a value: the routines key their tables by a payload type through it (`runtime/actions/`). */
template<typename T>
struct TypeTag {
  consteval TypeTag() = default;
};

/** Whether `T` is `bool` or an `std::integral_constant<bool, ...>`: what a condition lambda may return
 * (`meta/lambda.h`).
 */
template<typename T>
struct is_bool : std::false_type {};

template<bool Value>
struct is_bool<std::integral_constant<bool, Value>> : std::true_type {};

template<>
struct is_bool<bool> : std::true_type {};

template<typename T>
static constexpr bool is_bool_v = is_bool<T>::value;

}  // namespace commpass::utils
