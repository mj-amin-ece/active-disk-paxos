#pragma once

#include "net/address/ip_address.h"
#include "net/position.h"
#include "system/peer_list.h"
#include "system/system.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>

/*
 * The lookups of a cluster's discovered remotes (layer 3, system): a name or an (IP, port) endpoint to the
 * remote's position. The cluster fills it as discovery adds remotes and reads it for `remote(name)` and
 * `discovered_position(ip, port)`; every other table of the framework is indexed by position directly.
 */

namespace commpass::system {

/**
 * The lookups of a cluster's discovered remotes: by name and by (IP, port) endpoint, both to the remote's position.
 * The endpoint key carries the port: an IP-only key would collapse two processes on one host. There is no GID map:
 * the RDMA backend keeps its own queue-pair tables by position.
 */
class Index {
 private:
  std::unordered_map<std::string, net::Position> m_by_name;
  std::unordered_map<std::uint64_t, net::Position> m_by_endpoint;  // endpoint_key(ip, port)

 public:
  Index() = default;
  Index(const Index &) = delete;
  Index(Index &&) = delete;

  /** Record a discovered remote under its name and its endpoint; a later remote with the same key replaces it. */
  void add(const RemoteSystem &remote) {
    m_by_name[remote.name()] = remote.position();
    m_by_endpoint[endpoint_key(remote.interface().default_ip(), remote.port())] = remote.position();
  }

  /** The position of the discovered remote named `name`, or none. */
  [[nodiscard]] std::optional<net::Position> by_name(const std::string &name) const {
    const auto it = m_by_name.find(name);
    return it == m_by_name.end() ? std::nullopt : std::optional{it->second};
  }

  /** The position of the discovered remote at `(ip, port)`, or none. */
  [[nodiscard]] std::optional<net::Position> by_endpoint(const net::IpAddress &address, std::uint16_t port) const {
    const auto it = m_by_endpoint.find(endpoint_key(address, port));
    return it == m_by_endpoint.end() ? std::nullopt : std::optional{it->second};
  }
};

}  // namespace commpass::system
