#pragma once

#include "net/address/ip_address.h"
#include "net/position.h"
#include "utils/constants.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

/*
 * The peer list (layer 3, system): the `name=ip[:port]` entries a program hands `init`, parsed, checked against
 * this process's own endpoint, and sorted into the position order every node computes alike. The bootstrap
 * loops' helpers for the peers still owing an answer and for the deadline live here too.
 */

namespace commpass::system {

/**
 * The address a commpass process listens on: its host's IP and the UDP port the process bound.
 *
 * The port is what makes several processes on one host distinguishable: the IP alone names the machine, not the
 * process. It is the same value the discovery record carries (`System::port`), so a peer-list entry and the record
 * it eventually produces agree by construction.
 */
struct Endpoint {
  net::IpAddress ip;
  std::uint16_t port{constants::DEFAULT_PORT};

  [[nodiscard]] bool operator==(const Endpoint &other) const = default;
};

/**
 * Packs an (IP, UDP port) pair into the single 48-bit key every lookup by endpoint in the framework uses:
 * `host-order IP << 16 | port`.
 *
 * One shared derivation, so the cluster `Index` and the bootstrap round's tables (`discovery::run_round`) cannot
 * drift apart. They must agree on what "the same peer process" means. Each of them keying it its own way is exactly
 * how a co-hosted twin ends up collapsed into its sibling.
 *
 * \param address the peer's cluster IP
 * \param port the UDP port that peer's process bound
 * \return the packed key
 */
[[nodiscard]] inline std::uint64_t endpoint_key(const net::IpAddress &address, std::uint16_t port) {
  return (static_cast<std::uint64_t>(address.get_host_u32()) << 16U) | port;
}

/** \see endpoint_key(const net::IpAddress &, std::uint16_t) */
[[nodiscard]] inline std::uint64_t endpoint_key(const Endpoint &endpoint) {
  return endpoint_key(endpoint.ip, endpoint.port);
}

/**
 * The positions in `keys` whose key is not in `answered`: the peers a bootstrap round re-sends its initial datagram
 * to at a retransmit tick.
 *
 * Both bootstrap phases (`discovery::discover` and `discovery::exchange`) send one datagram per peer and then wait.
 * Neither can assume it arrived. A datagram is lost when the receiver's queue overflows under a burst, or when it
 * arrives before that process has bound its socket. On the RDMA path both phases run on the one identity port.
 * There a datagram is lost too when the receiver is still in the other phase and drops it on the `OobHeader` phase
 * check. Nothing acknowledges these datagrams, so the only repair is to ask again, and this is who to ask.
 *
 * `keys` is one `endpoint_key` per peer position, in the caller's order, with `0` marking a position that must
 * never be sent to (the entry naming this process itself). The sentinel cannot collide with a real peer:
 * `endpoint_key` packs the port into its low 16 bits, and a bound port is never 0. `parse_endpoint` and the facade
 * both throw on a port of 0.
 *
 * \param keys one key per peer position; 0 skips the position
 * \param answered the keys of the peers that owe nothing more (the round's sets of peers heard or confirmed)
 * \return the positions still owing an answer, ascending
 */
[[nodiscard]] std::vector<std::size_t> unanswered_positions(std::span<const std::uint64_t> keys,
                                                            const std::set<std::uint64_t> &answered);

/**
 * The instant a bootstrap loop must give up, or `std::nullopt` for "never".
 *
 * Both loops (`discovery::discover` and `discovery::exchange`) wait for all of their peers, and by default they
 * wait forever. That is the right default for a cluster that is merely slow to start. It is the wrong one for an
 * automated run, where a mistyped peer list costs the whole job's wall clock. `Options::bootstrap_timeout` opts
 * into the second regime, and this is the one place that turns it into an instant.
 *
 * The budget is per loop, measured from `start` (the moment that loop began), not a cumulative bootstrap budget.
 * Discovery gets the full timeout, and so does every exchange round after it. Each round is an independent wait
 * for a different set of answers, and the option's documentation promises this.
 *
 * \param timeout the configured budget, or `std::nullopt` to wait forever
 * \param start when the loop began
 * \return the deadline, or `std::nullopt` if there is none
 */
[[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
bootstrap_deadline(std::optional<std::chrono::milliseconds> timeout,
                   std::chrono::steady_clock::time_point start) noexcept;

/**
 * Parses a peer-list address: `"10.0.0.1"` or `"10.0.0.1:13300"`.
 *
 * The port is optional and defaults to `constants::DEFAULT_PORT`, so a peer list written for one process per host
 * needs no port.
 *
 * \param address the address part of a `name=ip[:port]` peer-list entry
 * \return the parsed endpoint
 * \throws `ConfigError` (`invalid-address`) when the port is present but not a decimal number in `[1, 65535]`.
 *         Port 0 names no process, so it is a misconfiguration rather than a request for the default.
 * \throws `ConfigError` (`invalid-address`) when the address part is not an IPv4 address (from `net::IpAddress`).
 */
[[nodiscard]] Endpoint parse_endpoint(const std::string &address);

/** A peer-list entry, parsed and resolved against the local identity. */
struct Peer {
  std::string name;
  Endpoint endpoint;

  /** Whether this entry names the local process: its (IP, port) pair, not just its IP. */
  bool is_self{false};
};

/**
 * What a bootstrap loop says when its deadline expires: the budget it spent and every peer that never answered, each
 * as `name(ip:port)`.
 *
 * The names are the whole point of the message. A bootstrap that gives up is almost always a peer-list or firewall
 * problem, and "which peers" is the answer to it. The names are the same set the debug ticks print, in an exception
 * the operator cannot miss.
 *
 * \param timeout the budget that expired (`Options::bootstrap_timeout`)
 * \param pending the peers that still owe an answer (\see unanswered_positions)
 * \return the message of the `EnvironmentError` (`peer-unreachable`) the round throws
 */
[[nodiscard]] std::string bootstrap_timeout_message(std::chrono::milliseconds timeout, std::span<const Peer> pending);

/**
 * Parses a whole peer list and marks the entry that names the local process.
 *
 * The entry is self when its (IP, port) pair is the local one. With two processes on one host the bound port is the
 * only thing that tells a process which entry is itself. Matching by IP alone would claim the co-hosted twin's
 * entry too, and the twin would drop out of this process's cluster.
 *
 * A non-empty list in which no entry is self is a misconfiguration that discovery cannot recover from. This
 * process's hellos would come from an (ip, port) no peer has listed, so every peer drops them, and every node waits
 * forever. This function is the one place that can see it, so it throws rather than let the cluster deadlock
 * silently.
 *
 * A list carrying the same (ip, port) twice throws as well: it has an unambiguous fix. The pair is the process
 * identity every downstream table keys on (`endpoint_key`). A repeated entry collapses into one peer there while
 * the discovery loop still waits for the count the list declared: a hang with nothing in the logs.
 *
 * \param entries the `(name, ip[:port])` pairs handed to `Commpass::init`
 * \param local this process's own endpoint (its interface IP and `Options::port`)
 * \return one Peer per entry, in list order
 * \throws `ConfigError` (`invalid-address`) when an entry is malformed, as `parse_endpoint` throws it.
 * \throws `ConfigError` (`invalid-address`) when two entries name the same (ip, port). Names are not checked: only
 *         the pair is an identity.
 * \throws `ConfigError` (`peer-list-without-self`) when the list is not empty and no entry is self.
 */
[[nodiscard]] std::vector<Peer> resolve_peer_list(const std::vector<std::pair<std::string, std::string>> &entries,
                                                  const Endpoint &local);

/**
 * The peer list in position order: ascending host-order IPv4 address, then ascending port. The index in the result
 * is the entry's `net::Position`; every node computes the same order from the same list.
 * \param peers the list `resolve_peer_list` returned (self marked)
 * \return the same entries, sorted
 */
[[nodiscard]] std::vector<Peer> order_by_endpoint(std::vector<Peer> peers);

/**
 * The position of the entry marked `is_self` in a list `order_by_endpoint` sorted.
 * \throws `ConfigError` (`peer-list-without-self`) when no entry is self (`resolve_peer_list` throws on that list
 *         earlier).
 */
[[nodiscard]] net::Position self_position(std::span<const Peer> ordered);

/**
 * Whether two peer-list entries name the same host: a multi-process configuration. Ports are ignored on purpose.
 * What matters is that one NIC carries two commpass processes, which a backend that owns the interface
 * (`Entry::one_process_per_host`) cannot serve.
 *
 * \param entries the `(name, ip[:port])` pairs handed to `Commpass::init`
 * \return true if any IP appears more than once
 * \throws `ConfigError` (`invalid-address`) when an entry is malformed, as `parse_endpoint` throws it.
 */
[[nodiscard]] bool has_colocated_peers(const std::vector<std::pair<std::string, std::string>> &entries);

}  // namespace commpass::system
