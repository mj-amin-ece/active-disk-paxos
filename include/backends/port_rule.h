#pragma once

#include <cstdint>
#include <linux/ethtool.h>
#include <netinet/in.h>

/*
 * The flow-steering rule of a process's port (layer 7, backends), shared by the UDP and AF_XDP backends:
 * `ethtool -N <if> flow-type udp4 dst-port <port> action <queue>`. The NIC then processes the port's datagrams on
 * the queue the configuration names (SystemConfiguration::queues).
 */

namespace commpass::backends {

/** The mask that matches the whole destination port. */
inline constexpr std::uint16_t MATCH_WHOLE_PORT = 0xFFFF;

/** An ethtool ntuple rule over UDPv4: what to match (`spec`) and which bits of it count (`mask`). */
struct PortRule {
  ethtool_tcpip4_spec spec;
  ethtool_tcpip4_spec mask;
};

/**
 * The rule that steers every UDPv4 datagram addressed to `port` to the socket's queue, and nothing else. The
 * destination port in network byte order, its mask all ones; every other field of spec and mask zero (any source,
 * any destination address, any type of service).
 */
[[nodiscard]] inline PortRule port_rule(std::uint16_t port) noexcept {
  PortRule rule{};
  rule.spec.pdst = htons(port);
  rule.mask.pdst = MATCH_WHOLE_PORT;
  return rule;
}

}  // namespace commpass::backends
