#pragma once

// A frame built by hand over a scratch buffer. A test hands it to a routine table or to a frame sink in place of a
// frame a backend received.
#include "mem/buffer.h"
#include "meta/payload_tag.h"
#include "net/frame.h"
#include "net/header/frame_header.h"
#include "net/packet.h"
#include "net/position.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>

namespace test_support {

/**
 * A frame carrying `T`'s tag with `payload_bytes` zeroed body bytes after the eight-byte frame header, built over
 * `scratch` (which must hold at least `8 + payload_bytes`). `from` is the header's sender and the frame's.
 */
template<typename T>
inline commpass::net::Frame<> frame_of(std::span<std::uint8_t> scratch, std::size_t payload_bytes,
                                       commpass::net::Position from = commpass::net::Position{1}) {
  using namespace commpass;
  if (scratch.size() < net::FrameHeader::size + payload_bytes) {
    throw std::invalid_argument("frame_of: the scratch buffer is too small");
  }

  net::FrameHeader header;
  header.set_tag(meta::tag_of<T>()).set_sender(from).set_length(static_cast<std::uint16_t>(payload_bytes));
  std::memcpy(scratch.data(), &header, net::FrameHeader::size);
  std::memset(scratch.data() + net::FrameHeader::size, 0, payload_bytes);

  return net::Frame<>(
      from,
      net::Packet<mem::ViewBuffer>(mem::ViewBuffer(scratch.data(), net::FrameHeader::size + payload_bytes),
                                   net::FrameHeader::size));
}

}  // namespace test_support
