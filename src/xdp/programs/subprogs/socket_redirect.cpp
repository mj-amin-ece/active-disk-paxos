#include "xdp/programs/subprogs/socket_redirect.h"

#include "utils/error.h"
#include "xdp/socket_redirect_elf.inc"  // SOCKET_REDIRECT_ELF: src/xdp/socket_redirect.c compiled at build time

#include <bpf/libbpf.h>
#include <cstring>
#include <fmt/format.h>

/*
 * The redirect program over its embedded object (layer 6, xdp): the port set in the read-only data before loading,
 * and the XSK map's descriptor. Each AF_XDP socket of the instance registers in the map, one socket per queue of
 * the set.
 */

namespace commpass::xdp {

std::span<const std::uint8_t> SocketRedirect::embedded_object() noexcept {
  return SOCKET_REDIRECT_ELF;
}

void SocketRedirect::set_port(std::uint16_t port) {
  struct bpf_map *rodata = bpf_object__find_map_by_name(m_object.get(), ".rodata");
  if (rodata == nullptr) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "redirect: the embedded object has no read-only data for the port");
  }
  if (const int status = bpf_map__set_initial_value(rodata, &port, sizeof port); status < 0) {
    throw EnvironmentError(
        ErrorCode::XDP_SETUP,
        fmt::format("redirect: the port {} cannot be set in the program: {}", port, strerror(-status)));
  }
}

int SocketRedirect::redirect_map_fd() const noexcept {
  const struct bpf_map *map = bpf_object__find_map_by_name(m_object.get(), "xsk_map");
  return bpf_map__fd(map);
}

SocketRedirect::SocketRedirect(std::uint16_t port) : SubProgram(embedded_object(), "redirect") {
  set_port(port);
}

}  // namespace commpass::xdp
