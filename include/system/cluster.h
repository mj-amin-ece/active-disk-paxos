#pragma once

#include "mem/buffer.h"
#include "net/position.h"
#include "system/index.h"
#include "system/peer_list.h"
#include "system/record.h"
#include "system/system.h"

#include <array>
#include <chrono>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

/*
 * The cluster (layer 3, system): this process's local system, its peer list in position order, and the remotes
 * discovery found, each at its position. The facade owns one; discovery fills it; every backend and the register
 * engine read their peers from it by position.
 */

namespace commpass::system {

/**
 * The cluster this process belongs to: the local system, the peer list in position order, and the remotes discovery
 * found. A node's identity is its position: the index of its entry in the peer list sorted by (IP, port), self
 * included. Every per-peer table in the framework is indexed by it and sized `size()`, with self's slot unused.
 */
class Cluster {
 private:
  LocalSystem m_local;

  /** The peer list in position order; empty for a single node. */
  std::vector<Peer> m_order;
  net::Position m_self{0};

  /** The discovered remotes, in position order; self has no entry here. */
  std::vector<RemoteSystem> m_remotes;
  Index m_remote_index;

  /**
   * How long one exchange round may wait for a silent peer, or nullopt to wait forever (the default). Set once, from
   * `Options::bootstrap_timeout`, in the `Commpass` constructor: `discovery::exchange` is called by the RDMA contexts,
   * which never see the Options.
   */
  std::optional<std::chrono::milliseconds> m_bootstrap_timeout{std::nullopt};

  /** The record `discovery::discover` sent, blobs included: what an exchange round answers a late hello with. */
  std::optional<std::array<std::uint8_t, DiscoveryRecord::SIZE>> m_local_record;

 public:
  /** A cluster around the local system built from `args` (the interface name); no positions, no remotes yet. */
  template<typename... LocalSystemArgs>
  explicit Cluster(LocalSystemArgs &&...args) : m_local(std::forward<LocalSystemArgs>(args)...) {}

  Cluster(const Cluster &) = delete;
  Cluster(Cluster &&) = delete;

  ~Cluster() = default;

  /**
   * Number the peers: `peers` is `resolve_peer_list`'s result, sorted here by (IP, port); the index in the sorted
   * list is the position, self included. Called once by `Commpass`, before discovery.
   * \throws `LogicError` (`internal`) when called twice.
   * \throws `ConfigError` (`peer-list-without-self`) when no entry is self.
   */
  void assign_positions(std::span<const Peer> peers);

  /** The cluster's size, self included: 1 for a single node. */
  [[nodiscard]] std::size_t size() const noexcept { return m_order.empty() ? 1 : m_order.size(); }

  /** This node's position. */
  [[nodiscard]] net::Position self() const noexcept { return m_self; }

  /** Every position but self, ascending. */
  [[nodiscard]] std::vector<net::Position> peers() const;

  /**
   * The peer list's entry at a position: its name and endpoint, known before discovery.
   * \throws `LogicError` (`unknown-position`) when the position is outside the cluster.
   */
  [[nodiscard]] const Peer &peer_entry(net::Position position) const;

  /**
   * The position of the peer named `name` in the list.
   * \throws `LogicError` (`unknown-position`) when no entry has that name.
   */
  [[nodiscard]] net::Position position(const std::string &name) const;

  /** The position of the list's entry at `(ip, port)`; nullopt when the list has none there. */
  [[nodiscard]] std::optional<net::Position> list_position(const net::IpAddress &address,
                                                           std::uint16_t port) const noexcept;

  /**
   * Record a discovered remote at the position its endpoint has in the list.
   * \throws `LogicError` (`unknown-position`) when the remote's endpoint is not in the list, or is self.
   * \throws `LogicError` (`internal`) when that position already holds a remote.
   */
  void add_remote(RemoteSystem &&remote);

  /**
   * The discovered remote at `position`.
   * \throws `LogicError` (`unknown-position`) when the position is self, outside the cluster, or not discovered yet.
   */
  [[nodiscard]] const RemoteSystem &remote(net::Position position) const;

  /** `remote(position)` without the throw: nullptr in the same cases (the hot path's drop). */
  [[nodiscard]] const RemoteSystem *find_remote(net::Position position) const noexcept;

  /**
   * The position of the discovered remote at `(ip, port)`: how the UDP and AF_XDP receive paths resolve a sender
   * from the source endpoint of a datagram. Nullopt when no discovered remote has that endpoint.
   */
  [[nodiscard]] std::optional<net::Position> discovered_position(const net::IpAddress &address,
                                                                 std::uint16_t port) const noexcept;

  /** The discovered remotes, in position order. */
  [[nodiscard]] std::span<const RemoteSystem> remotes() const noexcept { return m_remotes; }

  /** The discovered remote named `name`. \throws `LogicError` (`unknown-position`) when no discovered remote has it. */
  [[nodiscard]] const RemoteSystem &remote(const std::string &name) const;

  /** The local system: this process's interface, kernel, role and port. */
  [[nodiscard]] const LocalSystem &local() const;

  /** The local system, to record its name, role and port at init. */
  [[nodiscard]] LocalSystem &local();

  /** Keep the record discovery sent (its bytes, blobs included), for the exchange rounds' late-hello answer. */
  void set_local_record(const std::array<std::uint8_t, DiscoveryRecord::SIZE> &record) { m_local_record = record; }

  /** The record discovery sent, or nullopt on a cluster discovery never ran on. */
  [[nodiscard]] const std::optional<std::array<std::uint8_t, DiscoveryRecord::SIZE>> &local_record() const noexcept {
    return m_local_record;
  }

  /**
   * Set the budget one `discovery::exchange` round gives a silent peer. The `Commpass` constructor calls it once,
   * with `Options::bootstrap_timeout`. Every `discovery::exchange` call gets the full value, measured from its own
   * start. \see Options::bootstrap_timeout
   * \param timeout the budget, or `std::nullopt` (the default) to wait forever
   * \return this cluster, for chaining
   */
  Cluster &set_bootstrap_timeout(std::optional<std::chrono::milliseconds> timeout) noexcept {
    m_bootstrap_timeout = timeout;
    return *this;
  }

  /** \return the per-round `discovery::exchange` budget. \see set_bootstrap_timeout */
  [[nodiscard]] std::optional<std::chrono::milliseconds> bootstrap_timeout() const noexcept {
    return m_bootstrap_timeout;
  }
};

}  // namespace commpass::system
