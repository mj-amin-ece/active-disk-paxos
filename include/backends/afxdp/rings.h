#pragma once

#include <xdp/xsk.h>

/*
 * The two ring shapes of libxdp (layer 7, backends), under the names the AF_XDP backend uses. A producer ring is one
 * user space fills: the fill ring of the UMEM, the TX ring of the socket. A consumer ring is one the kernel fills:
 * the completion ring of the UMEM, the RX ring of the socket. `umem.h` and `socket.h` hold one pair each.
 */

namespace commpass::backends::afxdp {

using RingProd = struct xsk_ring_prod;
using RingCons = struct xsk_ring_cons;

}  // namespace commpass::backends::afxdp
