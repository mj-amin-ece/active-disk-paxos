#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <functional>
#include <limits>

/*
 * A node's position (layer 2, net): its index in the cluster's peer list, the identity every table is indexed by and
 * every frame names as its sender. A 16-bit value with "unknown" as its default; printable through fmt and hashable,
 * so it keys maps and logs alike.
 */

namespace commpass::net {

/**
 * A node's position in its cluster: the index of its entry in the peer list sorted by IPv4 address and UDP port, self
 * included. Every node computes the same number for every peer, because every node has the same list. So the
 * position is the identity every per-peer table is indexed by, and the sender every frame names. The default is
 * "unknown": a remote not yet placed in a cluster.
 */
struct Position {
  /** The value of a position not yet assigned (the default): the largest 16-bit value. \see known */
  static constexpr std::uint16_t UNKNOWN = std::numeric_limits<std::uint16_t>::max();
  std::uint16_t value{UNKNOWN};

  constexpr Position() = default;

  /** The position with index `index`. */
  constexpr explicit Position(std::uint16_t index) noexcept : value(index) {}

  /** The position as a table subscript. */
  [[nodiscard]] constexpr std::size_t index() const noexcept { return value; }

  /** Whether the position has been assigned (a remote placed in a cluster). */
  [[nodiscard]] constexpr bool known() const noexcept { return value != UNKNOWN; }

  constexpr auto operator<=>(const Position &) const = default;
};

}  // namespace commpass::net

/** A position prints as its number. */
template<>
struct fmt::formatter<commpass::net::Position> : fmt::formatter<unsigned> {
  /** The position's value formatted as an unsigned. */
  template<typename Context>
  auto format(commpass::net::Position position, Context &context) const {
    return fmt::formatter<unsigned>::format(position.value, context);
  }
};

/** A position hashes as its number. */
template<>
struct std::hash<commpass::net::Position> {
  /** The hash of the position's value. */
  std::size_t operator()(commpass::net::Position position) const noexcept {
    return std::hash<std::uint16_t>{}(position.value);
  }
};
