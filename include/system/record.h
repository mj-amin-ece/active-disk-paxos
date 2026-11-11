#pragma once

#include "net/address/ip_address.h"
#include "net/address/mac_address.h"
#include "net/oob_header.h"
#include "net/position.h"
#include "system/nic/xdp_support.h"
#include "system/role.h"
#include "system/system.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

/*
 * The discovery record (layer 3, system): the bytes a node sends in the discovery round and reads from each
 * peer. They say who the node is and what it supports, and carry one capability blob per backend that has
 * something to say. The backends' hooks write and read the blobs; `discovery/` sends and receives the record.
 */

namespace commpass::system {

/**
 * What a backend contributes to the discovery record: its id on the wire, whether a node supports it, and its two
 * hooks. `write` builds its capability blob from the local node; `parse` reads one into a remote. Both are null for
 * a backend with nothing to say (UDP). The registry assembles one per entry (`backends::Registry::capability_hooks`);
 * this header, a layer below the backends, knows the shape only.
 */
struct CapabilityHook {
  std::uint32_t kind;  ///< `backends::Kind`'s id (the name's hash)
  std::string_view name;
  bool (*supported)(const System &);

  /** The blob from the local node (empty: none); the registry closes it over the backend options. */
  std::function<std::vector<std::uint8_t>(const LocalSystem &)> write;
  void (*parse)(RemoteSystem &, std::span<const std::uint8_t>);
};

/**
 * The record a node sends in the discovery round: a struct of pinned size, written big-endian. The common part
 * names the node: its role, port, the position it computed from its peer list, its MAC and IP, its XDP support,
 * the two kernel flags. The blob area carries a count and then one capability blob per backend that has one. Each
 * blob is `[id(4)][length(1)][bytes]` with the backend kind's 32-bit id (the name's hash). A blob whose id this
 * program registered no backend for is carried as opaque bytes and skipped. No interface index: it is meaningful
 * on the sender's host only. `read` throws on a record of another version. The receiver cross-checks `position`
 * against the one its own list gives the sender. Two nodes with different lists thus fail discovery with
 * `ConfigError` (`peer-list-mismatch`) instead of running with disagreeing tables.
 */
struct DiscoveryRecord {
  struct Blob {
    std::uint32_t kind;  ///< `backends::Kind`'s id
    std::vector<std::uint8_t> bytes;
  };

  /** version(1) role(1) port(2) position(2) mac(6) ip(4) xdp(4) backends(1). */
  static constexpr std::size_t COMMON_SIZE = 21;

  /** `[count(1)]` then `[id(4)][length(1)][bytes]` per blob; the rest zero. The 64 bytes hold RDMA's 30 (the port, two
   * flags, the arena geometry) and AF_XDP's 9 (the queue set) with their headers. */
  static constexpr std::size_t BLOB_AREA = 64;
  static constexpr std::size_t SIZE = COMMON_SIZE + BLOB_AREA;

  /**
   * The `backends` byte: bit 0 whether the kernel loads XDP programs, bit 1 whether it has AF_XDP sockets; the
   * other bits are zero. A kind's support is its probe over the record and its blob, not a bit.
   */
  static constexpr std::uint8_t XDP_BIT = 1U << 0U;     ///< bit 0: the kernel loads XDP programs
  static constexpr std::uint8_t AF_XDP_BIT = 1U << 1U;  ///< bit 1: the kernel has AF_XDP sockets
  std::uint8_t version{net::OOB_VERSION};
  Role role{Role::MEMBER};
  std::uint16_t port{0};
  net::Position position;
  net::MacAddress mac;
  net::IpAddress ip;
  XdpSupport xdp_support{XdpSupport::NONE};
  std::uint8_t backends{0};
  std::vector<Blob> blobs;

  /** Build the local node's record: the common part from `local`, one blob per hook with a `write`. */
  [[nodiscard]] static DiscoveryRecord of(const LocalSystem &local, net::Position self,
                                          std::span<const CapabilityHook> hooks);

  /** Write the record's wire form into `out`. \throws `ConfigError` (`peer-record`) when the blobs do not fit the
   * area. */
  void write(std::span<std::uint8_t, SIZE> out) const;

  /**
   * The record `bytes` describe.
   * \throws `ConfigError` (`peer-record`) when the version is another, or a blob runs past the area. A role byte
   *         naming no `Role` is clamped to MEMBER and a port of 0 to `constants::DEFAULT_PORT`, each with a debug log.
   */
  [[nodiscard]] static DiscoveryRecord read(std::span<const std::uint8_t, SIZE> bytes);

  /**
   * The remote this record describes: a remote `NetworkInterface` (MAC, IP, XDP support), the two flags, the role
   * and the port. Every blob is applied by the hook with its backend's kind; a blob of a backend no hook names is
   * skipped with a debug log. The position is not applied: the cluster assigns it from the list
   * (`Cluster::add_remote`). A malformed blob throws what the hook's `parse` throws.
   */
  [[nodiscard]] RemoteSystem to_remote(std::span<const CapabilityHook> hooks) const;
};

}  // namespace commpass::system
