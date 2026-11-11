#pragma once

#include <cstdint>

/*
 * A node's role in its cluster (layer 3, system): a member that hosts and serves, or a client that only issues
 * operations. Chosen in the options, carried by the discovery record, read by the register engine when it
 * builds a replica set.
 */

namespace commpass::system {

/**
 * A node's membership role in the cluster.
 *
 * Chosen in the options (`Commpass::Options::role`), recorded on the local System and carried by the discovery
 * record. Every node thus holds every peer's role, and all nodes derive the same replica set without any agreement
 * round.
 *
 * - MEMBER (the default) is a full member: it hosts a replica slot for every register, serves requests, is counted
 *   in quorums, and may issue operations. A server-only node is a MEMBER that simply never issues operations: a
 *   behaviour, not a role.
 * - CLIENT issues operations but hosts nothing: it never serves, is never counted in quorums, and advertises no
 *   one-sided atomic words.
 *
 * The wire carries the role as one byte; a byte naming no enumerator is clamped to MEMBER on receive (\see
 * DiscoveryRecord::read).
 */
enum class Role : std::uint8_t {
  MEMBER = 0,
  CLIENT = 1,
};

}  // namespace commpass::system
