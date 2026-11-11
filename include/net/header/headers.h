#pragma once

#include <cstddef>
#include <type_traits>

/*
 * A backend's wire layout as a type (layer 2, net): the ordered list of the headers in front of its payload. The total
 * size and each header's offset are computed at compile time. Each backend declares its own: AF_XDP has
 * `HeadersTuple<EthernetHeader, IpHeader, UdpHeader, FrameHeader>`, UDP and RDMA UC have `HeadersTuple<FrameHeader>`.
 * `Packet` reads the headers through it.
 */

namespace commpass::net {

/**
 * An ordered list of header types, with the headers' total size and the byte offset of each within them.
 * \tparam Hdrs the headers, in wire order
 */
template<typename... Hdrs>
struct HeadersTuple {
  /** The headers' total size in bytes. */
  static constexpr std::size_t size = (Hdrs::size + ...);

  /**
   * The byte offset of `Hdr` within the headers: the sizes of the headers before it, summed. A header not in the
   * list is a compile-time error.
   */
  template<typename Hdr>
  static constexpr std::size_t offset() {
    static_assert((std::is_same_v<Hdr, Hdrs> || ...), "Header not found in Headers");
    // Add each header's size until Hdr is reached: the fold stops at the first header that is Hdr, because
    // `!is_same && (offset += size)` is false there and `&&` short-circuits the rest.
    std::size_t offset = 0;
    ((!std::is_same_v<Hdr, Hdrs> && (offset += Hdrs::size)) && ...);
    return offset;
  }
};

/** No headers at all: a payload at the start of the buffer. */
template<>
struct HeadersTuple<> {
  static constexpr std::size_t size = 0;

  /** No header has an offset here: 0, for the templates that ask uniformly. */
  template<typename Hdr>
  static constexpr std::size_t offset() {
    return 0;
  }
};

}  // namespace commpass::net
