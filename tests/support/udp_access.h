#pragma once

// Test-only access to the UDP backend (a friend). The socket is replaced under the library, so its next receive
// fails with an errno the loop does not survive (ENOTSOCK) and run() throws `EnvironmentError` (`socket-io`).
#include "backends/udp/backend.h"

#include <fcntl.h>
#include <unistd.h>

namespace test_support {

struct UdpAccess {
  /** Dup /dev/null onto the backend's socket descriptor: every later socket call on it fails with ENOTSOCK; the
   * Socket's close() then closes the dup, nothing leaks. */
  static void replace_socket_with_devnull(commpass::backends::udp::Backend &backend) {
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void) ::dup2(devnull, backend.m_socket.fd());
      (void) ::close(devnull);
    }
  }
};

}  // namespace test_support
