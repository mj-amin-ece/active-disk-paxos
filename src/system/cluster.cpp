#include "system/cluster.h"

#include "system/peer_list.h"
#include "utils/error.h"

#include <algorithm>
#include <fmt/format.h>
#include <stdexcept>
#include <string>
#include <vector>

/*
 * The cluster's lookups (layer 3, system): the positions assigned from the sorted peer list, the remotes kept in
 * position order as discovery adds them. Then the lookups by position, name and endpoint.
 */

namespace commpass::system {

void Cluster::assign_positions(std::span<const Peer> peers) {
  if (!m_order.empty()) {
    throw LogicError(ErrorCode::INTERNAL, "Cluster::assign_positions: the positions are assigned once");
  }
  m_order = order_by_endpoint(std::vector<Peer>(peers.begin(), peers.end()));
  m_self = self_position(m_order);
}

std::vector<net::Position> Cluster::peers() const {
  std::vector<net::Position> out;
  out.reserve(size() - 1);
  for (std::size_t i = 0; i < m_order.size(); ++i) {
    const net::Position position{static_cast<std::uint16_t>(i)};
    if (position != m_self) {
      out.push_back(position);
    }
  }
  return out;
}

const Peer &Cluster::peer_entry(net::Position position) const {
  if (position.index() >= m_order.size()) {
    throw LogicError(ErrorCode::UNKNOWN_POSITION,
                     fmt::format("cluster: no peer at position {} (the cluster has {})", position, size()));
  }
  return m_order[position.index()];
}

net::Position Cluster::position(const std::string &name) const {
  for (std::size_t i = 0; i < m_order.size(); ++i) {
    if (m_order[i].name == name) {
      return net::Position{static_cast<std::uint16_t>(i)};
    }
  }
  throw LogicError(ErrorCode::UNKNOWN_POSITION, fmt::format("cluster: no peer named {}", name));
}

std::optional<net::Position> Cluster::list_position(const net::IpAddress &address, std::uint16_t port) const noexcept {
  for (std::size_t i = 0; i < m_order.size(); ++i) {
    if (m_order[i].endpoint.ip == address && m_order[i].endpoint.port == port) {
      return net::Position{static_cast<std::uint16_t>(i)};
    }
  }
  return std::nullopt;
}

void Cluster::add_remote(RemoteSystem &&remote) {
  const auto position = list_position(remote.interface().default_ip(), remote.port());
  if (!position.has_value() || *position == m_self) {
    throw LogicError(ErrorCode::UNKNOWN_POSITION,
                     fmt::format("cluster: {}:{} is not a peer of this list",
                                 remote.interface().default_ip().to_string(), remote.port()));
  }
  if (find_remote(*position) != nullptr) {
    throw LogicError(ErrorCode::INTERNAL,
                     fmt::format("cluster: position {} ({}:{}) already holds a remote", *position,
                                 remote.interface().default_ip().to_string(), remote.port()));
  }

  // Kept in position order: inserted before the first remote with a greater position. The vector is mutated during
  // discovery only; the backends take their references after it.
  remote.set_position(*position);
  const auto place = std::ranges::lower_bound(m_remotes, *position, {}, &RemoteSystem::position);
  const auto inserted = m_remotes.insert(place, std::move(remote));
  m_remote_index.add(*inserted);
}

const RemoteSystem *Cluster::find_remote(net::Position position) const noexcept {
  const auto it = std::ranges::lower_bound(m_remotes, position, {}, &RemoteSystem::position);
  return it != m_remotes.end() && it->position() == position ? &*it : nullptr;
}

const RemoteSystem &Cluster::remote(net::Position position) const {
  const RemoteSystem *remote = find_remote(position);
  if (remote == nullptr) {
    throw LogicError(ErrorCode::UNKNOWN_POSITION,
                     fmt::format("cluster: no discovered peer at position {} (self is {}, the cluster has {})",
                                 position, m_self, size()));
  }
  return *remote;
}

std::optional<net::Position> Cluster::discovered_position(const net::IpAddress &address,
                                                          std::uint16_t port) const noexcept {
  return m_remote_index.by_endpoint(address, port);
}

const RemoteSystem &Cluster::remote(const std::string &name) const {
  const auto position = m_remote_index.by_name(name);
  if (!position.has_value()) {
    throw LogicError(ErrorCode::UNKNOWN_POSITION, fmt::format("cluster: no discovered peer named {}", name));
  }
  return remote(*position);
}

LocalSystem &Cluster::local() {
  return m_local;
}

const LocalSystem &Cluster::local() const {
  return m_local;
}

}  // namespace commpass::system
