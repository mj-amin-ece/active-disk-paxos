#pragma once

#include "net/header/frame_wire.h"
#include "net/position.h"

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>

/*
 * The commpass frame header (layer 2, net): the eight bytes every backend puts in front of a payload, after its own
 * transport headers. They hold the magic, the version, the tag of the payload type, the sender's position and the
 * payload's length. The backends stamp and read it; the kernel-side programs match it; `frame_filter.h` classifies by
 * it.
 */

namespace commpass::net {

/**
 * The commpass frame header: eight bytes in front of every payload on every backend, after the transport headers.
 * Network byte order, so the kernel-side programs read it with bpf_ntohs. `magic` tells a frame from a bootstrap
 * straggler and from noise on the data socket. The OOB header's first byte is 0x50 on a little-endian host and
 * 0x43 on a big-endian one, never this magic. `tag` names the payload type: the hash of the type's name,
 * `meta::tag_of<T>()`. `sender` is the sender's position; no GID or address is used for identity. `length` is the
 * payload's byte count, what the receiver hands the routine.
 */
struct __attribute__((packed)) FrameHeader {
  /** The wire header's definition (`frame_wire.h`), shared with the embedded redirect. */
  static constexpr std::size_t size = COMMPASS_FRAME_HDR;
  static constexpr std::uint8_t MAGIC = COMMPASS_FRAME_MAGIC;
  static constexpr std::uint8_t VERSION = COMMPASS_FRAME_VERSION;

  std::uint8_t magic{MAGIC};
  std::uint8_t version{VERSION};
  std::uint16_t tag_be{0};
  std::uint16_t sender_be{0};
  std::uint16_t length_be{0};

  /** Whether the magic and the version are this library's. */
  [[nodiscard]] bool valid() const noexcept { return magic == MAGIC && version == VERSION; }

  /** The payload type's tag (`meta::tag_of<T>()`), in host order. */
  [[nodiscard]] std::uint16_t tag() const noexcept { return ntohs(tag_be); }

  /** The sender's position in the cluster. */
  [[nodiscard]] Position sender() const noexcept { return Position{ntohs(sender_be)}; }

  /** The payload's length in bytes, in host order. */
  [[nodiscard]] std::uint16_t length() const noexcept { return ntohs(length_be); }

  /** Write the payload type's tag in network order. \return this header */
  FrameHeader &set_tag(std::uint16_t tag) noexcept {
    tag_be = htons(tag);
    return *this;
  }

  /** Write the sender's position in network order. \return this header */
  FrameHeader &set_sender(Position sender) noexcept {
    sender_be = htons(sender.value);
    return *this;
  }

  /** Write the payload's length in network order. \return this header */
  FrameHeader &set_length(std::uint16_t length) noexcept {
    length_be = htons(length);
    return *this;
  }
};

static_assert(sizeof(FrameHeader) == FrameHeader::size);

}  // namespace commpass::net
