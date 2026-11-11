#pragma once

// A test over the loopback needs nothing from the host (init runs without root) but one kernel rule:
// SO_BINDTODEVICE (the identity port's binding to `lo`) needs CAP_NET_RAW before Linux 5.7. A test that attaches
// XDP, writes a cgroup, adds a netfilter rule or creates a veth pair keeps its own root guard.
#include "net/socket.h"

#include <unistd.h>

namespace test_support {

/** True when this process may not bind a socket to a device: not root, on a kernel before 5.7. */
inline bool bind_to_device_needs_root() {
  return ::geteuid() != 0 && !commpass::net::Socket::unprivileged_bind_to_device();
}

inline constexpr const char *BIND_TO_DEVICE_REASON = "SO_BINDTODEVICE needs CAP_NET_RAW before Linux 5.7";

}  // namespace test_support
