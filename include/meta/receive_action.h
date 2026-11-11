#pragma once

#include <cstdint>

/*
 * The kernel-side verdict (layer 5, meta): what the XDP program does with a packet once a kernel-side routine's updates
 * ran. It passes the packet on, drops it, or sends it back out. The receive and timeout sub-programs translate it to
 * an XDP verdict.
 */

namespace commpass::meta {

/**
 * The verdict of a kernel-side routine on a packet its updates ran on: the DSL's third noun, next to the condition
 * and the updates. `RETURN_NOW` makes the dispatcher return the verdict at once, without calling the next program.
 */
enum class ReceiveAction : std::uint8_t {
  PASS,  ///< pass the packet to the next program: `XDP_PASS`
  DROP,  ///< drop the packet at once: `RETURN_NOW | XDP_DROP`
  RETX   ///< send the packet back out of the interface it came in on: `RETURN_NOW | XDP_TX`
};

}  // namespace commpass::meta
