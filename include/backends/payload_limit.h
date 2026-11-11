#pragma once

#include "utils/error.h"

#include <cstddef>
#include <fmt/format.h>
#include <string_view>

/*
 * The payload check every backend's `create_packet` runs (layer 7, backends): a payload larger than what the
 * backend carries in one packet throws `ConfigError` (`payload-too-large`). The message names the limit and what it
 * is; the check runs before any slot or frame is taken. Each backend calls it with its own limit. UDP and RDMA: the
 * arena slot less the frame header. AF_XDP: the smaller of the interface's MTU and the UMEM frame, less the headers.
 */

namespace commpass::backends {

/**
 * Refuse a payload a backend cannot carry, naming the limit: every `create_packet` checks here before it slices a
 * slot or a frame. An oversize payload is then a configuration error with the number in it, not a truncated frame
 * or an exception from deep inside the arena.
 *
 * \param payload the bytes the caller wants to send
 * \param limit the most this backend carries in one packet
 * \param where what the limit is (the slot, the MTU of an interface)
 * \throws `ConfigError` (`payload-too-large`) when `payload > limit`.
 */
inline void check_payload(std::size_t payload, std::size_t limit, std::string_view where) {
  if (payload > limit) {
    throw ConfigError(ErrorCode::PAYLOAD_TOO_LARGE,
                      fmt::format("payload of {} bytes exceeds the {}-byte limit of {}", payload, limit, where));
  }
}

}  // namespace commpass::backends
