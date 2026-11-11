#pragma once

#include <compare>
#include <cstdint>

/*
 * The ABD tag (layer 8, runtime): a (sequence, writer id) pair packed into one word so that the lexicographic
 * order is the integer order. That is what a one-word CAS on the one-sided plane compares. The protocol cores mint
 * and compare them; the engine never reads one.
 */

namespace commpass::registers {

/**
 * Multi-writer ABD tag: a packed 64-bit (seq, wid) pair with seq in the high bits, so the lexicographic (seq, wid)
 * order is the integer order on `raw`.
 *
 * The wid is the node's position in the ascending sort of every cluster (default IP, UDP port) tuple: its member
 * rank. It is defined on every node whatever its role, and distinct for two processes on one host. It is not a
 * replica index. It is stable and identical on every node, unlike `RemoteSystem::index()`, which is a
 * process-local construction counter.
 */
struct Tag {
  static constexpr unsigned WID_BITS = 16;
  // The sequence takes the bits above the writer id: all ones in 64 minus WID_BITS bits.
  static constexpr std::uint64_t MAX_SEQ = (std::uint64_t{1} << (64 - WID_BITS)) - 1;

  std::uint64_t raw{0};

  /**
   * Pack (seq, wid) into one word.
   * \param seq the sequence number (must be <= MAX_SEQ).
   * \param wid the writer id.
   * \return the packed tag.
   */
  [[nodiscard]] static constexpr Tag make(std::uint64_t seq, std::uint16_t wid) { return Tag{(seq << WID_BITS) | wid}; }

  /** The sequence number: the high 48 bits. */
  [[nodiscard]] constexpr std::uint64_t seq() const { return raw >> WID_BITS; }

  /** The writer id: the low 16 bits. */
  [[nodiscard]] constexpr std::uint16_t wid() const {
    return static_cast<std::uint16_t>(raw & ((std::uint64_t{1} << WID_BITS) - 1));
  }

  constexpr auto operator<=>(const Tag &) const = default;
};

}  // namespace commpass::registers
