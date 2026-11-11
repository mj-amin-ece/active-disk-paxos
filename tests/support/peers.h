#pragma once

#include "net/address/ip_address.h"
#include "net/address/mac_address.h"
#include "net/position.h"
#include "system/cluster.h"
#include "system/record.h"
#include "system/role.h"
#include "system/system.h"
#include "utils/constants.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <string>
#include <vector>

/**
 * Test doubles for peers: a discovery record built field by field through `system::DiscoveryRecord`, never by byte
 * offset. The layout itself is pinned by tests/unit/discovery/record_test.cpp; everything else that needs a
 * RemoteSystem without a NIC goes through make_remote.
 */
namespace test_support {

struct PeerSpec {
  std::string name;
  std::string ip;
  std::uint16_t port = commpass::constants::DEFAULT_PORT;
  commpass::system::Role role = commpass::system::Role::MEMBER;
  std::array<std::uint8_t, commpass::net::MacAddress::size> mac{};

  /** The position the remote carries when built outside a cluster, and the one its record names; a cluster's
   * add_remote assigns it otherwise. The braces stay: a designated initialiser may leave the member out. */
  // NOLINTNEXTLINE(readability-redundant-member-init)
  commpass::net::Position position{};
};

/** The spec as a record: the common part, no capability blobs. */
inline commpass::system::DiscoveryRecord record_struct(const PeerSpec &spec) {
  commpass::system::DiscoveryRecord record;
  record.role = spec.role;
  record.port = spec.port;
  record.position = spec.position;
  record.mac = commpass::net::MacAddress(spec.mac.data());
  record.ip = commpass::net::IpAddress(spec.ip);
  record.xdp_support = commpass::system::XdpSupport::NONE;
  record.backends = 0;

  return record;
}

/** The record's bytes, as discovery would carry them. */
inline std::array<std::uint8_t, commpass::system::DiscoveryRecord::SIZE> record_of(const PeerSpec &spec) {
  std::array<std::uint8_t, commpass::system::DiscoveryRecord::SIZE> record{};
  record_struct(spec).write(record);
  return record;
}

/** The spec as a remote system: its record read back, then its name and, when the spec has one, its position. */
inline commpass::system::RemoteSystem make_remote(const PeerSpec &spec) {
  commpass::system::RemoteSystem remote = commpass::system::DiscoveryRecord::read(record_of(spec)).to_remote({});
  remote.set_name(spec.name);
  if (spec.position.known()) {
    remote.set_position(spec.position);
  }
  return remote;
}

/**
 * Number the peers of a hand-built cluster through the real `Cluster::assign_positions`. The list is the specs plus
 * the local system's own endpoint (the address of its interface and its port). A later `add_remote` of one of the
 * specs then lands at its position. The local system is named `self_name` when it has no name yet.
 */
inline void assign_positions(commpass::system::Cluster &cluster, std::initializer_list<PeerSpec> specs,
                             const std::string &self_name = "self") {
  if (!cluster.local().has_name()) {
    cluster.local().set_name(self_name);
  }

  std::vector<commpass::system::Peer> peers;
  peers.push_back({.name = cluster.local().name(),
                   .endpoint = {cluster.local().interface().default_ip(), cluster.local().port()},
                   .is_self = true});
  for (const PeerSpec &spec : specs) {
    peers.push_back({.name = spec.name, .endpoint = {commpass::net::IpAddress(spec.ip), spec.port}, .is_self = false});
  }

  cluster.assign_positions(peers);
}

}  // namespace test_support
