#pragma once

#include "mem/buffer.h"
#include "net/packet.h"

/*
 * The multicast capability (layer 7, backends): one transmission the network fans out to the cluster. The hardware
 * group of RDMA, the joined group of UDP or its unicast loop when the peers' ports differ. A backend that has one
 * returns it from `Backend::multicast()`; without one the convenience falls to `transmit_broadcast`.
 */

namespace commpass::backends {

/**
 * Deliver a packet to every cluster node with (at most) one send, letting the network replicate it where the
 * backend allows it. Delivery is unreliable and the payload is limited to one MTU: intended for small periodic
 * messages (heartbeats, notifications), not bulk data. `Backend::multicast` stamps the frame header and comes here
 * when the object exists.
 */
class Multicast {
 public:
  virtual ~Multicast() = default;

  /**
   * Transmit the stamped packet once for the whole cluster. One post to the address handle of the group (RDMA), one
   * datagram to the joined group (UDP), or one per peer when the peers' ports differ (UDP's unicast loop).
   * \return false when the backend refused the frame now (dropped, freed, counted in the stats)
   */
  virtual bool transmit(net::Packet<mem::ViewBuffer> &packet) = 0;

  /**
   * Whether the transmission is one frame that reaches the members of the group alone: RDMA's hardware group, UDP's
   * joined group. False on the unicast loop.
   */
  [[nodiscard]] virtual bool is_group() const noexcept = 0;
};

}  // namespace commpass::backends
