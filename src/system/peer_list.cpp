#include "system/peer_list.h"

#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

/*
 * The peer list's operations (layer 3, system): an entry parsed, the list resolved against this process and
 * sorted into position order, the bootstrap loops' pending peers, deadline and timeout message.
 */

namespace commpass::system {

std::vector<std::size_t> unanswered_positions(std::span<const std::uint64_t> keys,
                                              const std::set<std::uint64_t> &answered) {
  std::vector<std::size_t> pending;
  pending.reserve(keys.size());
  for (std::size_t i = 0; i < keys.size(); i++) {
    // A key of 0 is this process's own entry, which is never sent to. Any other key outside `answered` is pending.
    if (keys[i] != 0 && !answered.contains(keys[i])) {
      pending.push_back(i);
    }
  }
  return pending;
}

std::optional<std::chrono::steady_clock::time_point>
bootstrap_deadline(std::optional<std::chrono::milliseconds> timeout,
                   std::chrono::steady_clock::time_point start) noexcept {
  if (!timeout.has_value()) {
    return std::nullopt;  // wait forever: the default
  }
  return start + *timeout;
}

std::string bootstrap_timeout_message(std::chrono::milliseconds timeout, std::span<const Peer> pending) {
  return fmt::format("Bootstrap timed out after {} ms: still missing {}", timeout.count(),
                     fmt::join(pending | std::views::transform([](const Peer &peer) {
                                 return fmt::format("{}({}:{})", peer.name, peer.endpoint.ip.to_string(),
                                                    peer.endpoint.port);
                               }),
                               ", "));
}

Endpoint parse_endpoint(const std::string &address) {
  const auto colon = address.rfind(':');
  if (colon == std::string::npos) {
    // No port: the one-process-per-host default every existing peer list uses.
    return {net::IpAddress(address), constants::DEFAULT_PORT};
  }

  const std::string port_text = address.substr(colon + 1);
  std::uint32_t value = 0;
  const char *const begin = port_text.data();
  const char *const end = begin + port_text.size();
  const auto [stopped_at, error] = std::from_chars(begin, end, value);
  // from_chars alone is not enough: it stops at the first non-digit, so the check that it consumed everything is
  // what rejects `13300x`. A leading space or sign is refused by from_chars itself. Port 0 is not bindable, so it
  // names no process: a misconfiguration, not a request for the default.
  if (error != std::errc{} || stopped_at != end || value == 0 || value > std::numeric_limits<std::uint16_t>::max()) {
    throw ConfigError(ErrorCode::INVALID_ADDRESS,
                      "invalid peer address \"" + address + "\": expected ip[:port] with a port in 1-65535");
  }
  return {net::IpAddress(address.substr(0, colon)), static_cast<std::uint16_t>(value)};
}

std::vector<Peer> resolve_peer_list(const std::vector<std::pair<std::string, std::string>> &entries,
                                    const Endpoint &local) {
  std::vector<Peer> peers;
  peers.reserve(entries.size());
  std::unordered_set<std::uint64_t> seen;
  seen.reserve(entries.size());
  bool found_self = false;

  for (const auto &[name, address] : entries) {
    const Endpoint endpoint = parse_endpoint(address);
    // A repeated (ip, port) is a hand-edit slip, and it does not degrade gracefully. The pair is the process
    // identity everything downstream keys on, so the second entry collapses into the first in the round's table
    // and in the cluster Index. The number of peers the discovery loop waits for still counts both. The loop then
    // blocks forever on a peer that cannot exist, with nothing in the logs. Named here, where the list is in view.
    if (!seen.insert(endpoint_key(endpoint)).second) {
      throw ConfigError(ErrorCode::INVALID_ADDRESS,
                        "duplicate peer address \"" + endpoint.ip.to_string() + ":" + std::to_string(endpoint.port)
                            + "\": every peer-list entry must name a distinct (ip, port) process");
    }
    const bool is_self = endpoint == local;
    found_self = found_self || is_self;
    peers.emplace_back(Peer{.name = name, .endpoint = endpoint, .is_self = is_self});
  }

  // Nothing matched us: our hellos would go out from an (ip, port) no peer has listed. Every peer would drop them
  // as foreign traffic, and no node would ever complete discovery. The message gives the pair to compare against
  // the list: a missing `:port` on our own entry is the usual cause.
  if (!peers.empty() && !found_self) {
    throw ConfigError(
        ErrorCode::PEER_LIST_WITHOUT_SELF,
        fmt::format(
            "no peer-list entry matches this process ({}:{}): the cluster cannot converge; name this process's ip[:port] in the list",
            local.ip.to_string(), local.port));
  }
  return peers;
}

std::vector<Peer> order_by_endpoint(std::vector<Peer> peers) {
  std::ranges::sort(
      peers, {}, [](const Peer &peer) { return std::make_tuple(peer.endpoint.ip.get_host_u32(), peer.endpoint.port); });
  return peers;
}

net::Position self_position(std::span<const Peer> ordered) {
  for (std::size_t i = 0; i < ordered.size(); ++i) {
    if (ordered[i].is_self) {
      return net::Position{static_cast<std::uint16_t>(i)};
    }
  }
  throw ConfigError(ErrorCode::PEER_LIST_WITHOUT_SELF, "self_position: no entry of the peer list names this process");
}

bool has_colocated_peers(const std::vector<std::pair<std::string, std::string>> &entries) {
  std::unordered_set<std::uint32_t> seen;
  seen.reserve(entries.size());
  for (const auto &[name, address] : entries) {
    if (!seen.insert(parse_endpoint(address).ip.get_host_u32()).second) {
      return true;
    }
  }
  return false;
}

}  // namespace commpass::system
