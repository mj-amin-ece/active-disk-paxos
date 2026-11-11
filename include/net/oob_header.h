#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

/*
 * The header of the bootstrap datagrams (layer 2, net): the eight bytes every discovery or exchange datagram starts
 * with. They hold a magic that doubles as an endianness sentinel, the wire-format version, the bootstrap phase and a
 * flag. The checks the bootstrap loops and the data plane run on the header are here too, with the reasons for the
 * design.
 */

namespace commpass::net {

// The framing of the bootstrap datagrams.
//
// Every UDP datagram of the bootstrap (both configurations of `discovery::run_round`, `discover` and `exchange`)
// carries a fixed 8-byte header, sent in native byte order. The 4-byte magic doubles as an endianness sentinel. A
// peer of the other endianness reads a different value and drops the datagram, which surfaces a wire-format
// mismatch instead of corrupting state in silence.
//
// The three checks at receive time are O(1) per datagram. The magic matches: the datagram is from a commpass
// binary. The version matches: the binaries are compatible. The phase matches: the datagram belongs to the current
// bootstrap phase, so a stray datagram from the other phase on the same UDP port is rejected.
//
// The phase check is load-bearing, not defence in depth. Every bootstrap phase runs on the process's single
// identity port (`Options::port`): a fixed per-phase port would be one port per host, and two co-hosted processes
// would collide on it. The phase byte is the only thing that keeps `discovery::discover` and `discovery::exchange`
// from reading each other's datagrams. The data plane shares the port and tells a frame by its own first byte
// (`net::FrameHeader::MAGIC`, `net::classify`). This header's first byte on the wire is the magic's low byte in
// native order (0x50 on a little-endian host), never that value.
//
// Together the checks keep out random UDP noise from other processes on the port and stray packets from a previous
// run of the same binary. They also keep out the datagrams of a fast peer already in the next phase, and silent
// misparses between binaries that disagree on the wire format.

/** The header's first field: "COMP" in ASCII, and the endianness sentinel described above. */
inline constexpr std::uint32_t OOB_MAGIC = 0x434F4D50;

/**
 * The version of the bootstrap wire format this binary speaks: the header's second field. A receiver drops a datagram
 * of another version at the header check, before it reads the payload, so a peer of another version is never heard.
 * The number goes up with every incompatible change to the format, the discovery record's layout included. Two
 * binaries that disagree on the record then drop each other's datagrams and never misread them.
 * \see docs/internal/internals/serialization.md for what each version changed.
 */
inline constexpr std::uint16_t OOB_VERSION = 7;

/** The bootstrap phase a datagram belongs to: the header's `phase` byte. */
enum class OobPhase : std::uint8_t {
  DISCOVERY = 0,  ///< `discovery::discover`: the members' records
  EXCHANGE = 1,   ///< `discovery::exchange`: a backend's own exchange (the UC handshake, the UD queue pair number, the
                  ///< READ keys)
};

/** The `flag` byte of an initial datagram: a hello, which every receiver answers. */
inline constexpr std::uint8_t OOB_FLAG_INITIAL = 0;

/** The `flag` byte of the reply to a peer's initial datagram. */
inline constexpr std::uint8_t OOB_FLAG_REPLY = 1;

/** The header itself: eight packed bytes in native byte order, at the start of every bootstrap datagram. */
struct OobHeader {
  std::uint32_t magic;    ///< `OOB_MAGIC`
  std::uint16_t version;  ///< `OOB_VERSION`
  std::uint8_t phase;     ///< an `OobPhase`
  std::uint8_t flag;      ///< `OOB_FLAG_INITIAL` or `OOB_FLAG_REPLY`
} __attribute__((packed));

static_assert(sizeof(OobHeader) == 8, "OobHeader must be exactly 8 bytes on the wire");

inline constexpr std::size_t OOB_HEADER_SIZE = sizeof(OobHeader);

/**
 * Whether `hdr` is ours and of the expected phase: our magic, our version, `expected_phase`. The caller has checked
 * that at least `OOB_HEADER_SIZE` bytes were received (the `recvfrom` return value) before reading `hdr`.
 */
[[nodiscard]] inline bool oob_header_accept(const OobHeader &hdr, OobPhase expected_phase) noexcept {
  return hdr.magic == OOB_MAGIC && hdr.version == OOB_VERSION && hdr.phase == static_cast<std::uint8_t>(expected_phase);
}

/**
 * Whether `hdr` is ours, whatever its phase: our magic, our version, a phase we define. The bootstrap loops want
 * the phase-specific check above; this one is the data plane's. The data plane shares its UDP port with the
 * bootstrap phases, one port per process. It must recognise a straggler from any of them rather than dispatch it
 * as a payload. The caller has checked that at least `OOB_HEADER_SIZE` bytes were received before reading `hdr`.
 */
[[nodiscard]] inline bool oob_header_is_ours(const OobHeader &hdr) noexcept {
  return hdr.magic == OOB_MAGIC && hdr.version == OOB_VERSION
      && (hdr.phase == static_cast<std::uint8_t>(OobPhase::DISCOVERY)
          || hdr.phase == static_cast<std::uint8_t>(OobPhase::EXCHANGE));
}

/**
 * Whether a datagram that reached a data-plane socket is a bootstrap straggler: a late discovery hello or an
 * exchange retransmit from a peer still in a bootstrap phase. The data plane shares the port with them. Every
 * backend drops such a datagram instead of handing it to the routine chain as a payload; a routine's
 * `msg.get<T>()` on a hello would be out of range.
 *
 * \param data the received bytes (the UDP payload)
 * \param nbytes how many were received
 * \return true when the payload starts with one of our bootstrap headers
 */
[[nodiscard]] inline bool is_bootstrap_straggler(const std::uint8_t *data, std::size_t nbytes) noexcept {
  if (nbytes < OOB_HEADER_SIZE) {
    return false;
  }
  OobHeader hdr{};
  std::memcpy(&hdr, data, OOB_HEADER_SIZE);
  return oob_header_is_ours(hdr);
}

}  // namespace commpass::net
