#include "net/socket.h"

#include <net/if.h>
#include <sys/socket.h>

/*
 * The socket's one out-of-line part (layer 2, net): the probe of whether this kernel lets an unprivileged process
 * bind to a device.
 */

namespace commpass::net {

bool Socket::unprivileged_bind_to_device() noexcept {
  const unsigned loopback = if_nametoindex("lo");
  if (loopback == 0) {
    return false;
  }
  try {
    const Socket probe(AF_INET, SOCK_DGRAM, 0);
    probe.bind_to_device(loopback);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}

}  // namespace commpass::net
