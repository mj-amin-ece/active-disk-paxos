#pragma once

#include <cstdint>
#include <string_view>

/*
 * FNV-1a (layer 1, utils): the Fowler-Noll-Vo hash in its "1a" order, at 32 and 64 bits, with the authors' parameters.
 * The order: each byte is xor-ed into the hash, then the hash is multiplied by the prime. One home for its three uses
 * in the tree. The payload tag of a type (`meta/payload_tag.h`) folds the 32-bit hash to 16. The XDP compiler's cache
 * key (`xdp/compiler.cpp`) takes the 64-bit one. The multicast group's four bytes (`backends/rdma/multicast.cpp`) take
 * the 32-bit one.
 */

namespace commpass::utils {

/** FNV-1a's 32-bit parameters: the offset basis the hash starts at and the prime it multiplies by. */
inline constexpr std::uint32_t FNV1A_32_OFFSET_BASIS = 0x811C9DC5U;
inline constexpr std::uint32_t FNV1A_32_PRIME = 0x01000193U;

/** FNV-1a's 64-bit parameters. */
inline constexpr std::uint64_t FNV1A_64_OFFSET_BASIS = 0xcbf29ce484222325ULL;
inline constexpr std::uint64_t FNV1A_64_PRIME = 0x100000001b3ULL;

/** One step of the 32-bit hash: `byte` xor-ed into `hash`, the result multiplied by the prime. */
[[nodiscard]] constexpr std::uint32_t fnv1a_32(std::uint32_t hash, std::uint8_t byte) noexcept {
  return (hash ^ byte) * FNV1A_32_PRIME;
}

/** The 32-bit hash of `text`'s bytes. */
[[nodiscard]] constexpr std::uint32_t fnv1a_32(std::string_view text) noexcept {
  std::uint32_t hash = FNV1A_32_OFFSET_BASIS;
  for (const char character : text) {
    hash = fnv1a_32(hash, static_cast<std::uint8_t>(character));
  }
  return hash;
}

/** One step of the 64-bit hash. */
[[nodiscard]] constexpr std::uint64_t fnv1a_64(std::uint64_t hash, std::uint8_t byte) noexcept {
  return (hash ^ byte) * FNV1A_64_PRIME;
}

/** The 64-bit hash of `text`'s bytes. */
[[nodiscard]] constexpr std::uint64_t fnv1a_64(std::string_view text) noexcept {
  std::uint64_t hash = FNV1A_64_OFFSET_BASIS;
  for (const char character : text) {
    hash = fnv1a_64(hash, static_cast<std::uint8_t>(character));
  }
  return hash;
}

}  // namespace commpass::utils
