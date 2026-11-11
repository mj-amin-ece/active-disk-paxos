#pragma once

#include "xdp/programs/subprogram.h"

#include <cstdint>
#include <span>

/*
 * The AF_XDP redirect program (layer 6, xdp): the sub-program that sends this process's frames into the AF_XDP
 * socket of the queue they arrived on. It goes through the instance's XSK map keyed by the queue index, one socket
 * per queue of the set. Compiled at build time from `src/xdp/socket_redirect.c` and embedded, its port a word of
 * the read-only data set before loading. The AF_XDP backend attaches one per instance.
 */

namespace test_support {
struct XdpAccess;
}  // namespace test_support

namespace commpass::xdp {

/** The redirect of this process's frames into the AF_XDP socket of their queue. */
class SocketRedirect : public SubProgram {
 private:
  friend struct ::test_support::XdpAccess;  // the read-only data, for the tests

  /**
   * Set the port word of the object's read-only data, before the load (`bpf_map__set_initial_value`): the one
   * thing that differs between the instances' copies of the program.
   * \throws `EnvironmentError` (`xdp-setup`) when the object has no such data or the value cannot be set.
   */
  void set_port(std::uint16_t port);

 public:
  /** The XSK map's entries: a socket per queue index a NIC can have (the queue set's 64 bits). */
  static constexpr int MAX_QUEUES = 64;

  /** The redirect's object: `src/xdp/socket_redirect.c` compiled at build time by clang's BPF target. */
  [[nodiscard]] static std::span<const std::uint8_t> embedded_object() noexcept;

  /** The redirect program for the frames addressed to `port`, with its own XSK map.
   * \throws `EnvironmentError` (`xdp-setup`) when the embedded object does not open, or as `set_port` does. */
  explicit SocketRedirect(std::uint16_t port);
  ~SocketRedirect() override = default;

  /** The XSK map's descriptor, which each AF_XDP socket of the instance is registered in under its queue index. */
  [[nodiscard]] int redirect_map_fd() const noexcept;
};

}  // namespace commpass::xdp
