#pragma once

#include <bit>
#include <cstdint>
#include <optional>

/*
 * The byte order of one-sided atomic operands (layer 7, backends/rdma): a device presents a CAS's operands either in
 * host order or in the wire's. The backend finds out with one loopback CAS at construction instead of assuming. The
 * two shims apply the answer to every operand on its way in and out; a unit test pins the decision.
 */

namespace commpass::backends::rdma {

/** How this device presents one-sided atomic operands to the verbs consumer. */
enum class AtomicByteOrder {
  IDENTITY,  ///< host order in, host order out (mlx4, mlx5 and rxe)
  SWAPPED,   ///< wire (big-endian) order: the consumer swaps both ways
};

/**
 * What one probing CAS says. `compare` was sent against a word that held it. A device presenting operands in host
 * order returns `compare` itself; one presenting them in wire order returns its byte swap. Anything else is a device
 * this library does not understand.
 */
[[nodiscard]] constexpr std::optional<AtomicByteOrder> atomic_byte_order(std::uint64_t compare,
                                                                         std::uint64_t found) noexcept {
  if (found == compare) {
    return AtomicByteOrder::IDENTITY;
  }
  if (std::byteswap(found) == compare) {
    return AtomicByteOrder::SWAPPED;
  }
  return std::nullopt;
}

/** An operand as the device wants it. */
[[nodiscard]] constexpr std::uint64_t to_device(std::uint64_t value, AtomicByteOrder order) noexcept {
  return order == AtomicByteOrder::SWAPPED ? std::byteswap(value) : value;
}

/** A value the device returned, in host order. */
[[nodiscard]] constexpr std::uint64_t from_device(std::uint64_t value, AtomicByteOrder order) noexcept {
  return to_device(value, order);
}

}  // namespace commpass::backends::rdma
