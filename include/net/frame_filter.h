#pragma once

#include "net/header/frame_header.h"
#include "net/oob_header.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

/*
 * What a datagram on the data port is (layer 2, net): a frame of this cluster, a bootstrap straggler, or foreign bytes.
 * The first byte and the frame header's checks tell which. Every backend's receive path classifies through it before
 * dispatching.
 */

namespace commpass::net {

enum class FrameKind : std::uint8_t { FRAME, STRAGGLER, FOREIGN };

/**
 * What a payload that reached a data-plane socket is. A frame this cluster can dispatch has a valid header, a
 * sender below `cluster_size` and a length the bytes cover. A bootstrap straggler is a late discovery hello or an
 * exchange retransmit on the shared port, counted and dropped. Anything else is foreign bytes.
 * \param data the bytes after the transport headers
 * \param nbytes how many arrived
 * \param cluster_size the positions the cluster has (self included)
 */
[[nodiscard]] inline FrameKind classify(const std::uint8_t *data, std::size_t nbytes,
                                        std::size_t cluster_size) noexcept {
  if (nbytes >= FrameHeader::size && data[0] == FrameHeader::MAGIC) {
    FrameHeader hdr;
    std::memcpy(&hdr, data, FrameHeader::size);
    if (hdr.valid() && hdr.sender().index() < cluster_size && FrameHeader::size + hdr.length() <= nbytes) {
      return FrameKind::FRAME;
    }
    return FrameKind::FOREIGN;
  }
  return is_bootstrap_straggler(data, nbytes) ? FrameKind::STRAGGLER : FrameKind::FOREIGN;
}

}  // namespace commpass::net
