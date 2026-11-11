#include "discovery/bootstrap.h"

#include "discovery/round.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <array>
#include <cstdint>
#include <exception>
#include <fmt/format.h>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

/*
 * The two bootstrap rounds (layer 4, discovery): discovery, which trades the records and fills the cluster, and the
 * exchange, which trades a payload per peer for the RDMA contexts. Each is the round of `round.cpp` with its own
 * phase, peers and accept.
 */

namespace commpass::discovery {

namespace {
/**
 * Accepts one peer's payload for discovery. The record is parsed and checked against the endpoint it came from, its
 * position is cross-checked against the list of this node, the remote is built and added.
 * \return false to leave the peer pending. A record that fails to parse or carries a malformed blob is logged
 *         once per peer at ERROR. One advertising another endpoint is logged at DEBUG.
 * \throws `ConfigError` (`peer-list-mismatch`) when the sender numbers itself at another position than this
 *         node's list gives it: the two lists differ.
 */
bool accept_record(system::Cluster &cluster, std::span<const system::CapabilityHook> hooks, const RoundPeer &peer,
                   std::size_t index, mem::ViewBuffer payload, std::set<std::size_t> &failures) {
  const std::string &name = peer.name;
  std::optional<system::DiscoveryRecord> received;
  try {
    received = system::DiscoveryRecord::read(
        std::span<const std::uint8_t, system::DiscoveryRecord::SIZE>(payload.data(), system::DiscoveryRecord::SIZE));
  } catch (const std::exception &error) {
    if (failures.insert(index).second) {
      Logger::get().error("Discovery: the record of {} could not be read: {}", name, error.what());
    }
    return false;
  }

  // The record must advertise the port it is speaking from. A mismatch is a misconfigured peer (a process that
  // bound one port and was told to advertise another) or a forged record. Either way the cluster would then
  // address it on a port nothing listens on. The peer stays pending so a corrected record still lands.
  if (received->port != peer.endpoint.port) {
    Logger::get().debug("Discovery: {} advertised port {} but sent from {}; dropping the record", name, received->port,
                        peer.endpoint.port);
    return false;
  }

  // The same for the address. The cluster places a remote at the position of the endpoint its record advertises, so
  // a record naming another entry's address would land at that entry's position. The source endpoint is the
  // identity; the record must agree with it.
  if (received->ip != peer.endpoint.ip) {
    Logger::get().debug("Discovery: {} advertised {} but sent from {}; dropping the record", name,
                        received->ip.to_string(), peer.endpoint.ip.to_string());
    return false;
  }

  // The cross-check: the position the sender computed for itself must be the one this node's list gives its
  // endpoint. Otherwise the two lists differ, and every per-peer table would disagree. The throw leaves the round.
  const std::optional<net::Position> expected = cluster.list_position(peer.endpoint.ip, peer.endpoint.port);
  if (!expected.has_value() || *expected != received->position) {
    throw ConfigError(
        ErrorCode::PEER_LIST_MISMATCH,
        fmt::format(
            "peer {} ({}:{}) numbers itself {} but this node's peer list puts it at {}: the two lists differ (the same list, self included, must be given to every node)",
            name, peer.endpoint.ip.to_string(), peer.endpoint.port, received->position,
            expected.has_value() ? fmt::format("{}", *expected) : "nowhere"));
  }

  // A capability blob a hook refuses (`ConfigError`, `peer-record`) or a field a parser rejects: the peer stays
  // pending, logged once, and a corrected record still lands on its next datagram.
  const auto pending = [&](const std::exception &error) {
    if (failures.insert(index).second) {
      Logger::get().error("Discovery: the record of {} could not be read: {}", name, error.what());
    }
    return false;
  };
  std::optional<system::RemoteSystem> remote;
  try {
    remote = received->to_remote(hooks);
  } catch (const ConfigError &error) {
    return pending(error);
  } catch (const std::invalid_argument &error) {
    return pending(error);
  }

  cluster.add_remote(std::move(remote->set_name(name)));
  Logger::get().info("Discovered node: {}", name);
  return true;
}
}  // namespace

void discover(system::Cluster &cluster, std::span<const system::Peer> peers,
              std::optional<std::chrono::milliseconds> timeout, std::span<const system::CapabilityHook> hooks) {
  Logger::get().info("Discovering nodes...");

  // The record: the common part from the local system, the position this node computed for itself, one
  // capability blob per backend that has one. Kept on the cluster: an exchange round answers a late hello with
  // these same bytes.
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> record{};
  system::DiscoveryRecord::of(cluster.local(), cluster.self(), hooks).write(record);
  cluster.set_local_record(record);

  // Every peer but this node is sent the record and owes one back.
  const mem::ViewBuffer outgoing(record.data(), record.size());
  std::vector<RoundPeer> remotes;
  for (const system::Peer &peer : peers) {
    if (peer.is_self) {
      continue;  // names the local system; nothing to send to
    }
    remotes.push_back({.name = peer.name,
                       .endpoint = peer.endpoint,
                       .outgoing = outgoing,
                       .expected = system::DiscoveryRecord::SIZE});
  }

  // The peers whose record failed to read, so the error is logged once each and not on every retransmit tick. A
  // consistently garbled record would otherwise scroll the same line forever at the default level.
  std::set<std::size_t> failures;
  run_round({.phase = net::OobPhase::DISCOVERY,
             .label = "Discovery",
             .ifindex = static_cast<unsigned>(cluster.local().interface().ifindex()),
             .local_port = cluster.local().port(),
             .timeout = timeout,
             .late_hello_reply = std::nullopt},
            remotes, [&](std::size_t index, mem::ViewBuffer payload) {
              return accept_record(cluster, hooks, remotes[index], index, std::move(payload), failures);
            });
}

void exchange(const system::Cluster &cluster, std::vector<mem::ViewBuffer> data,
              std::function<void(const system::RemoteSystem &, const mem::ViewBuffer &)> &&callback) {
  if (data.size() != 1 && data.size() != cluster.size()) {
    throw LogicError(
        ErrorCode::BAD_ARGUMENT,
        fmt::format("discovery::exchange: {} payloads for {} positions (one for every peer, or one per position)",
                    data.size(), cluster.size()));
  }

  // The record a straggling peer still in discovery is answered with: the very bytes discovery sent, blobs
  // included, since the straggler must see the same capabilities everyone else saw. On a cluster discovery never
  // ran on (a hand-built one) it is a blob-less record.
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> record{};
  if (cluster.local_record().has_value()) {
    record = *cluster.local_record();
  } else {
    system::DiscoveryRecord::of(cluster.local(), cluster.self(), {}).write(record);
  }

  // Per-peer payloads are keyed by position: slot p is the payload for the peer at position p, self's slot
  // unused. The round's own index is the remotes' order, which is position order.
  std::vector<RoundPeer> peers;
  peers.reserve(cluster.remotes().size());
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    const mem::ViewBuffer &outgoing = data.size() == 1 ? data.front() : data[remote.position().index()];
    // Conventionally both ends use the same wire shape, so the size expected from a peer equals the size sent to it.
    peers.push_back({.name = remote.name(),
                     .endpoint = {.ip = remote.interface().default_ip(), .port = remote.port()},
                     .outgoing = outgoing,
                     .expected = outgoing.size()});
  }

  run_round({.phase = net::OobPhase::EXCHANGE,
             .label = "Exchange",
             .ifindex = static_cast<unsigned>(cluster.local().interface().ifindex()),
             .local_port = cluster.local().port(),
             .timeout = cluster.bootstrap_timeout(),
             .late_hello_reply = mem::ViewBuffer(record.data(), record.size())},
            peers, [&](std::size_t index, const mem::ViewBuffer &payload) {
              callback(cluster.remotes()[index], payload);
              return true;
            });
}

void exchange(const system::Cluster &cluster, mem::ViewBuffer data,
              std::function<void(const system::RemoteSystem &, const mem::ViewBuffer &)> &&callback) {
  exchange(cluster, std::vector<mem::ViewBuffer>{std::move(data)}, std::move(callback));
}

}  // namespace commpass::discovery
