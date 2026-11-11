#pragma once
#include <cstdint>

/*
 * A fixture of the bit-operation check: every operation here lacks its sentence, so the check finds each one.
 */

inline std::uint64_t pack(std::uint32_t kind, std::uint32_t index) { return (static_cast<std::uint64_t>(kind) << 32U) | index; }

inline std::uint32_t mix(std::uint32_t a, std::uint32_t b) { return a ^ b; }

inline std::uint32_t mask(std::uint32_t v) { return v & 0xFFU; }

inline std::uint32_t triple(std::uint32_t n) { return n * 3; }

inline std::uint32_t inverted(std::uint32_t m) { return ~m; }

inline void mark(std::uint64_t &have, unsigned r) { have |= 1ULL << r; }
