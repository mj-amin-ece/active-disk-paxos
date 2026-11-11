#include "backends/rdma/ibutils.h"

/*
 * The one device helper with a verbs call (layer 7, backends/rdma): the port's active MTU, or the fallback when the
 * device or the port cannot be queried.
 */

namespace commpass::backends::rdma {

ibv_mtu active_mtu(struct ibv_context *context, std::uint8_t port, ibv_mtu fallback) noexcept {
  struct ibv_port_attr port_attr{};
  if (context == nullptr || ibv_query_port(context, port, &port_attr) != 0) {
    return fallback;
  }
  return checked_mtu(port_attr.active_mtu, fallback);
}

}  // namespace commpass::backends::rdma
