#pragma once

#include "mem/arena_geometry.h"
#include "net/position.h"
#include "system/cpu/cpu.h"
#include "system/kernel.h"
#include "system/nic/network_interface.h"
#include "system/role.h"
#include "utils/constants.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

/*
 * A node of the cluster (layer 3, system): what every node knows about itself and learns about each peer: the
 * interface, the kernel's XDP support, the role, the port. `LocalSystem` describes this host; `RemoteSystem` is
 * built from a peer's discovery record (`record.h`).
 */

namespace commpass::system {

/**
 * One node of the cluster: the interface it runs on, whether its kernel has XDP and AF_XDP, its name, role and port.
 * A `LocalSystem` is this host. A `RemoteSystem` is a peer. During discovery every node sends its `DiscoveryRecord`
 * (`system/record.h`), built from its local system, and builds a remote from each record it receives.
 */
class System {
 protected:
  /** The interfaces described: the one the node runs on (a remote's record describes one). */
  std::vector<NetworkInterface> m_interfaces;

  /** The index in `m_interfaces` of the interface the node runs on; past every index until one is described. */
  std::size_t m_active_interface_index = std::numeric_limits<std::size_t>::max();

  std::string m_name;

  /** The node's membership role. \see Role */
  Role m_role{Role::MEMBER};

  /** The UDP port this node's process listens on. \see constants::DEFAULT_PORT */
  std::uint16_t m_port{constants::DEFAULT_PORT};

  /** \see afxdp_queues; mutable: the local node's is set through the const view the record's hooks get. */
  mutable std::optional<std::pair<std::uint64_t, bool>> m_afxdp_queues;

 public:
  System() = default;
  System(System &&other) noexcept = default;
  System &operator=(System &&other) noexcept = default;
  virtual ~System() = default;

  /** The interface the node runs on. \throws `EnvironmentError` (`no-interface`) when none was described. */
  [[nodiscard]] const NetworkInterface &interface() const;

  /**
   * The interface the node runs on, to record what is learnt about it.
   * \throws `EnvironmentError` (`no-interface`) when none was described.
   */
  [[nodiscard]] NetworkInterface &interface();

  /** Whether the node's kernel loads XDP programs (local: probed; remote: the record's bit). */
  [[nodiscard]] virtual bool is_xdp_supported() const = 0;

  /** Whether the node's kernel has AF_XDP sockets (local: probed; remote: the record's bit). */
  [[nodiscard]] virtual bool is_af_xdp_supported() const = 0;

  /** The node's name from the peer list; asserts one was recorded (\see has_name). */
  [[nodiscard]] const std::string &name() const {
    assert(!m_name.empty());
    return m_name;
  }

  /** Whether a name was recorded (`name()` asserts one was). */
  [[nodiscard]] bool has_name() const noexcept { return !m_name.empty(); }

  /** Record the node's name (the peer list's). \return this system */
  virtual System &set_name(const std::string &name) {
    m_name = name;
    return *this;
  }

  /** \return the node's membership role. \see Role */
  [[nodiscard]] Role role() const noexcept { return m_role; }

  /**
   * Record the node's membership role. The facade calls it on the local system (from `Commpass::Options::role`)
   * before the discovery record is built. A remote's role comes off the wire in `DiscoveryRecord::read`.
   * \return this system
   */
  System &set_role(Role role) noexcept {
    m_role = role;
    return *this;
  }

  /** \return the UDP port this node's process listens on. */
  [[nodiscard]] std::uint16_t port() const noexcept { return m_port; }

  /**
   * Record the UDP port this node's process listens on. The facade calls it on the local system (from
   * `Commpass::Options::port`) before the discovery record is built. A remote's port comes off the wire in
   * `DiscoveryRecord::read`, where a `0` is clamped to `constants::DEFAULT_PORT`.
   * \return this system
   */
  System &set_port(std::uint16_t port) noexcept {
    m_port = port;
    return *this;
  }

  /**
   * The AF_XDP queue set this node's record carries, or nothing when the record carries no AF_XDP blob. The set is
   * the 64-bit mask of the queues and whether the NIC steers the port to its one queue. A remote's is read from its
   * blob; the local one is what the AF_XDP hook advertised as the record was built. The two-instance rule
   * (`afxdp_addressable`) reads both. A raw pair: layer 3 names no backend type.
   */
  [[nodiscard]] const std::optional<std::pair<std::uint64_t, bool>> &afxdp_queues() const noexcept {
    return m_afxdp_queues;
  }

  /** Record the set: the blob's reader on a remote, the hook on the local node. The hook sees a const view as the
   * record is built, so the member is a mutable fact, as the interface's lazily probed ones. */
  void set_afxdp_queues(std::uint64_t mask, bool steered) const noexcept { m_afxdp_queues = std::pair{mask, steered}; }
};

/**
 * This host as a node: the one interface it runs on, described from the kernel, the running kernel's version, and
 * the kernel's XDP and AF_XDP support, probed on first use.
 */
class LocalSystem : public System {
 private:
  /**
   * The other interfaces of the host, each described once on request (`describe`) and kept under its name. A map
   * node's address is stable, so a reference handed out stays valid while the system lives.
   */
  std::map<std::string, NetworkInterface> m_described;
  const Kernel m_kernel;

  /** libbpf's program- and map-type probes, run once and cached. */
  mutable std::optional<bool> m_xdp_supported;
  mutable std::optional<bool> m_af_xdp_supported;

 public:
  /**
   * The one interface this node runs on, described (addresses, RDMA ports, ethtool features) and active; no other
   * interface of the host is touched. The XDP probe is not run here: the facade runs it when a decision needs it.
   * Describing an interface needs no privilege.
   * \throws `ConfigError` (`invalid-option`) when the interface name is empty: an empty name does not mean the
   *         loopback, a single node names "lo".
   * \throws `EnvironmentError` (`no-interface`) when the host has no interface with that name; the message names it.
   */
  explicit LocalSystem(const std::string &interface);
  LocalSystem(LocalSystem &&other) = default;
  ~LocalSystem() override = default;

  /**
   * Another interface of the host, described on the first request and cached under its name. The active interface's
   * own name returns the active interface.
   * \throws `EnvironmentError` (`no-interface`) when the host has no interface with that name; the message names it.
   */
  const NetworkInterface &describe(const std::string &name);

  /** The running kernel. */
  const Kernel &kernel() const;

  /** Whether this kernel loads XDP and EXT (`freplace`) programs for this process: libbpf's probes, run once and
   * cached; false without the privilege. */
  bool is_xdp_supported() const override;

  /** Whether this kernel has the XSKMAP type for this process: libbpf's probe, run once and cached; false without the
   * privilege. */
  bool is_af_xdp_supported() const override;
};

/**
 * A peer as a node. It holds what the peer's discovery record says: the interface, the two XDP flags, the role and
 * the port. It also holds the position the cluster gave it and whether the peer is believed reachable.
 */
class RemoteSystem : public System {
 private:
  bool m_is_xdp_supported;
  bool m_is_af_xdp_supported;

  /** The position the owning Cluster assigned; unknown before `Cluster::add_remote`. */
  net::Position m_position;

  /** \see reachable. Mutable and atomic: the cluster hands out const peers, a completion on the loop thread or the
   * application on any thread sets it. */
  mutable std::atomic<bool> m_reachable{true};

  /** The arena geometry the peer's RDMA blob advertised: what the geometry of this node must equal, since a one-sided
   * write lands on the layout of the peer. */
  std::optional<mem::ArenaGeometry> m_arena_geometry;

 public:
  /** A remote from what its record says: its interface, its kernel's two XDP flags, its role and its port. */
  RemoteSystem(NetworkInterface &&interface, bool is_xdp_supported, bool is_af_xdp_supported, Role role = Role::MEMBER,
               std::uint16_t port = constants::DEFAULT_PORT);

  /** Hand-written for the atomic flag, which is copied by value. */
  RemoteSystem(RemoteSystem &&other) noexcept
      : System(std::move(other)), m_is_xdp_supported(other.m_is_xdp_supported),
        m_is_af_xdp_supported(other.m_is_af_xdp_supported), m_position(other.m_position),
        m_reachable(other.m_reachable.load(std::memory_order_acquire)), m_arena_geometry(other.m_arena_geometry) {}

  /** Move-assignable so a cluster can keep its remotes in position order (`std::vector::insert`); the flag's value
   * moves with it. */
  RemoteSystem &operator=(RemoteSystem &&other) noexcept {
    System::operator=(std::move(other));
    m_is_xdp_supported = other.m_is_xdp_supported;
    m_is_af_xdp_supported = other.m_is_af_xdp_supported;
    m_position = other.m_position;
    m_reachable.store(other.m_reachable.load(std::memory_order_acquire), std::memory_order_release);
    m_arena_geometry = other.m_arena_geometry;
    return *this;
  }

  ~RemoteSystem() override = default;

  RemoteSystem &set_name(const std::string &name) override {
    System::set_name(name);
    return *this;
  }

  [[nodiscard]] bool is_xdp_supported() const override;
  [[nodiscard]] bool is_af_xdp_supported() const override;

  /** This node's position in its cluster. Unknown for a remote no cluster holds. */
  [[nodiscard]] net::Position position() const noexcept { return m_position; }

  /** Called once, by `Cluster::add_remote` (and by a test fixture building a remote by hand). */
  RemoteSystem &set_position(net::Position position) noexcept {
    m_position = position;
    return *this;
  }

  /** The arena geometry the peer's RDMA blob advertised, or nothing (no RDMA blob: UDP and AF_XDP need no agreement).
   */
  [[nodiscard]] const std::optional<mem::ArenaGeometry> &arena_geometry() const noexcept { return m_arena_geometry; }

  /** Record the arena geometry the peer advertised: the RDMA blob's reader calls it. */
  void set_arena_geometry(const mem::ArenaGeometry &geometry) noexcept { m_arena_geometry = geometry; }

  /**
   * Whether this peer is believed alive: true until a completion names it dead, or the application says so. The
   * completion is an RDMA send, re-send, one-sided write or one-sided read completing with an error status.
   * Crash-stop: the library never clears the flag. The register engine reads it to fail a batch that still needs
   * this peer at once instead of retransmitting to its deadline. Readable from any thread. A UC send to a dead peer
   * completes as a success (UC has no acknowledgement), and the UDP and AF_XDP backends have no signal at all. On
   * the message plane alone the flag is the application's to set.
   */
  [[nodiscard]] bool reachable() const noexcept { return m_reachable.load(std::memory_order_acquire); }

  /** Record the application's say (the detectors' hook): a protocol that detected a failure, or recovered one, tells
   * the engine. Any thread. */
  void set_reachable(bool reachable) const noexcept { m_reachable.store(reachable, std::memory_order_release); }
};

}  // namespace commpass::system
