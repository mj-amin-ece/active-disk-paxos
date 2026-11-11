#include "system/system.h"

#include "utils/error.h"

#include <algorithm>
#include <bpf/libbpf.h>

/*
 * The nodes' out-of-line parts (layer 3, system): the lookup of the active interface, the local system's one
 * described interface and its libbpf probes. A remote is constructed from a record's fields here too.
 */

namespace commpass::system {
const NetworkInterface &System::interface() const {
  if (m_interfaces.empty()) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE, "No active network interface");
  }
  if (m_active_interface_index >= m_interfaces.size()) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE, "Invalid active network interface index");
  }
  return m_interfaces[m_active_interface_index];
}

NetworkInterface &System::interface() {
  if (m_interfaces.empty()) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE, "No active network interface");
  }
  if (m_active_interface_index >= m_interfaces.size()) {
    throw EnvironmentError(ErrorCode::NO_INTERFACE, "Invalid active network interface index");
  }
  return m_interfaces[m_active_interface_index];
}

LocalSystem::LocalSystem(const std::string &interface) {
  if (interface.empty()) {
    throw ConfigError(ErrorCode::INVALID_OPTION,
                      "the interface name is empty: name the interface this node runs on (\"lo\" for a single node)");
  }
  // One interface described, no other touched. The host's bridges, management NICs and loopback are not opened,
  // queried or probed on behalf of a node that runs on none of them.
  m_interfaces.emplace_back(interface);
  m_active_interface_index = 0;
}

const NetworkInterface &LocalSystem::describe(const std::string &name) {
  if (name == interface().name()) {
    return interface();
  }
  return m_described.try_emplace(name, name).first->second;
}

bool LocalSystem::is_xdp_supported() const {
  if (!m_xdp_supported.has_value()) {
    m_xdp_supported = libbpf_probe_bpf_prog_type(BPF_PROG_TYPE_XDP, nullptr) == 1  // Supports XDP hooks
        && libbpf_probe_bpf_prog_type(BPF_PROG_TYPE_EXT, nullptr) == 1;  // Supports EXT hooks, required for `freplace`
  }
  return *m_xdp_supported;
}

bool LocalSystem::is_af_xdp_supported() const {
  if (!m_af_xdp_supported.has_value()) {
    m_af_xdp_supported = libbpf_probe_bpf_map_type(BPF_MAP_TYPE_XSKMAP, nullptr) == 1;
  }
  return *m_af_xdp_supported;
}

const Kernel &LocalSystem::kernel() const {
  return m_kernel;
}

RemoteSystem::RemoteSystem(NetworkInterface &&interface, bool is_xdp_supported, bool is_af_xdp_supported, Role role,
                           std::uint16_t port)
    : m_is_xdp_supported(is_xdp_supported), m_is_af_xdp_supported(is_af_xdp_supported) {
  m_interfaces.emplace_back(std::forward<NetworkInterface>(interface));
  m_active_interface_index = 0;
  m_role = role;
  m_port = port;
}

bool RemoteSystem::is_xdp_supported() const {
  return m_is_xdp_supported;
}

bool RemoteSystem::is_af_xdp_supported() const {
  return m_is_af_xdp_supported;
}
}  // namespace commpass::system
