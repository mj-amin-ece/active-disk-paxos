#pragma once

#include <cstdint>

/*
 * The XDP attach modes (layer 3, system): the best mode an interface takes, as the kernel's own flag values. The
 * word thus goes on the wire in the discovery record and comes back as the same mode. Probed by the facade
 * through `xdp::probe_support`; read by the AF_XDP backend and the kernel-side routines when they attach.
 */

namespace commpass::system {

/**
 * The best XDP attach mode an interface supports, for the interface the instance was given. It is probed once,
 * when a decision first needs it: the AF_XDP candidacy at init, the dispatcher, a kernel-side routine. The facade
 * probes with `xdp::probe_support` and stores the result with `NetworkInterface::set_xdp_support`; the value is NONE
 * while unknown. The discovery record carries it as 4 bytes at offset 16. The values are the kernel's
 * XDP_FLAGS_*_MODE bits (`xdp/attach_mode.h` asserts it) and must not change: they are on the wire.
 */
enum class XdpSupport : std::uint32_t {
  NONE = 0,
  SKB = 1U << 1,  ///< the generic mode, in the network stack (XDP_FLAGS_SKB_MODE)
  DRV = 1U << 2,  ///< the native mode, in the driver (XDP_FLAGS_DRV_MODE)
  HW = 1U << 3,   ///< offloaded to the NIC (XDP_FLAGS_HW_MODE)
};

}  // namespace commpass::system
