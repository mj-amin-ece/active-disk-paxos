#pragma once

#include "mem/buffer.h"
#include "system/cluster.h"
#include "system/peer_list.h"
#include "system/record.h"

#include <chrono>
#include <functional>
#include <optional>
#include <span>
#include <vector>

/*
 * The two bootstrap rounds (layer 4, discovery). Discovery is run by the facade's `init` to collect the members'
 * records into the cluster; the exchange is run by the RDMA contexts to trade a payload per peer. Both are
 * configurations of the one round in `round.h`.
 */

namespace commpass::discovery {

/**
 * Runs the membership round: sends this node's `DiscoveryRecord` to every peer of `peers` that is not self, adds
 * every answering record to `cluster` exactly once, returns when all are heard. The caller has set the local system's
 * name, role and port and assigned the positions, which the record carries. A record advertising another address or
 * port than the one it was sent from, or one that fails to parse, leaves its peer pending. A parse failure is logged
 * once per peer. A record whose sender numbers itself at another position than this node's list gives its endpoint
 * throws: the two lists differ. The record sent is kept on the cluster (`Cluster::local_record`).
 *
 * \param cluster the cluster to fill; its local system is the record sent
 * \param peers the resolved peer list, self included (`system::resolve_peer_list`)
 * \param timeout the round's budget, or nullopt to wait forever (`Options::bootstrap_timeout`)
 * \param hooks the backends' capability hooks (`backends::Registry::capability_hooks`)
 * \throws `ConfigError` (`peer-list-mismatch`) when the list of a peer differs from the list of this node. The
 *         round's own throws are those of `run_round`.
 */
void discover(system::Cluster &cluster, std::span<const system::Peer> peers,
              std::optional<std::chrono::milliseconds> timeout, std::span<const system::CapabilityHook> hooks);

/**
 * Runs the per-peer data round, which the RDMA contexts use after discovery: one payload for every peer, or one per
 * position. In the second form `data.size() == cluster.size()` and the caller fills slot p for the peer at position p;
 * self's slot is unused. Fires `callback` exactly once per peer with the payload that peer sent; the sizes match by
 * convention (both ends send the same shape). Answers a late discovery hello with the local record (see
 * `Round::late_hello_reply`). The round's budget is `cluster.bootstrap_timeout()`.
 *
 * Runs on this process's identity port, which must be free: calling this while a `udp::Backend` is alive throws
 * "Failed to bind socket".
 * \throws `LogicError` (`bad-argument`) when the vector is neither one payload nor one per position.
 */
void exchange(const system::Cluster &cluster, std::vector<mem::ViewBuffer> data,
              std::function<void(const system::RemoteSystem &, const mem::ViewBuffer &)> &&callback);

/** \see exchange(const system::Cluster &, std::vector<mem::ViewBuffer>, ...): the one-payload-for-all form. */
void exchange(const system::Cluster &cluster, mem::ViewBuffer data,
              std::function<void(const system::RemoteSystem &, const mem::ViewBuffer &)> &&callback);

}  // namespace commpass::discovery
