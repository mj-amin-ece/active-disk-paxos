#pragma once

#include "net/address/ip_address.h"
#include "net/position.h"

#include <cstdint>
#include <fmt/format.h>
#include <optional>
#include <span>
#include <string>
#include <utility>

/*
 * The multicast decision by the peers' ports (layer 7, backends): a pure function the UDP and the AF_XDP backends'
 * constructors call. A configured group when every process listens on one port (UDP), the
 * broadcast without a group, and the unicast loop over the peers whenever two ports differ. One datagram or frame
 * cannot reach two ports. Every node reads the same option and the same records, so every node decides alike.
 */

namespace commpass::backends {

/** How `multicast` (and `broadcast`) leave this process: one datagram to the group, one to the broadcast address, or
 * one per peer. */
enum class MulticastMode : std::uint8_t { GROUP, BROADCAST, UNICAST_LOOP };

/** What the cluster decided and why; the constructor logs the reason at INFO. */
struct MulticastByPort {
  MulticastMode mode;
  std::string reason;
};

/**
 * The cluster-wide decision: UNICAST_LOOP when any peer's port differs from `own_port` (the reason names the first
 * such peer's position and both ports), GROUP when `group` is set, BROADCAST otherwise.
 * \param peer_ports every remote's position and the port its record advertises
 */
[[nodiscard]] inline MulticastByPort
decide_multicast_by_port(const std::optional<net::IpAddress> &group, std::uint16_t own_port,
                         std::span<const std::pair<net::Position, std::uint16_t>> peer_ports) {
  for (const auto &[position, port] : peer_ports) {
    if (port != own_port) {
      return {
          MulticastMode::UNICAST_LOOP,
          fmt::format(
              "the unicast loop: the peer at position {} listens on port {}, this process on {}; one datagram cannot reach two ports",
              position.index(), port, own_port)};
    }
  }
  if (group.has_value()) {
    return {MulticastMode::GROUP, fmt::format("the multicast group {}", group->to_string())};
  }
  return {MulticastMode::BROADCAST, fmt::format("the limited broadcast on port {}", own_port)};
}

}  // namespace commpass::backends
