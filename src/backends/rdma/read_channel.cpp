#include "backends/rdma/read_channel.h"

#include "discovery/bootstrap.h"
#include "system/nic/rdma_port_rule.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <stdexcept>

/*
 * The paths of the read channel (layer 7, backends/rdma): the pairs created and the loopback one connected to itself,
 * the read handshake round. Then a peer's position checked to be a slot of this channel, and the passive read and the
 * three atomic posts over the pair a target needs. Last, a peer's advertised plane. The header carries the contract.
 */

namespace commpass::backends::rdma {

namespace {
// The send queue's depth of a pair. A small one serves: a passive read blocks until its completion, and the landing
// ring bounds the atomic posts in flight to one target (BaseContext::ATOMIC_SLOTS_PER_TARGET).
constexpr std::size_t READ_SEND_WR = 16;

// The read handshake's payload: this node's pair number for the peer and its atomic word plane. The rounds are told
// apart by their payload sizes alone (base_context.h): this struct must be its round's size.
struct ReadHandshake {
  std::uint32_t qpn;
  std::uint32_t atomic_rkey;
  std::uint64_t atomic_base;
  std::uint32_t atomic_words;
} __attribute__((packed));

static_assert(sizeof(ReadHandshake) == READ_HANDSHAKE_BYTES,
              "the read handshake is 20 bytes on the wire; 4 and 16 belong to the UD and UC rounds");
}  // namespace

/**
 * One RC pair per peer in INIT (its number is what the handshake advertises); the loopback pair built and connected
 * to itself with the patient retry policy. This node's plane is advertised with zero words when it cannot serve
 * atomics or hosts no replica. Every peer's pair is connected on its reply with the peer's plane kept: fail-fast on
 * hardware, patient but finite on a software device (\see RCQueuePair::retry_policy_for).
 */
ReadChannel::ReadChannel(BaseContext &context, const system::Cluster &cluster,
                         const system::NetworkInterface &interface, mem::BufferedArena &arena)
    : m_context(context), m_cluster(cluster), m_arena(arena) {
  const net::RdmaPort &port = interface.default_rdma_port();
  const RCQueuePair::RetryPolicy peer_retry_policy = peer_retry_policy_for(interface);
  create_peer_pairs(port);
  if (context.atomic_capable()) {
    create_loopback_pair(port);
  }
  m_atomic_rkeys.resize(cluster.size());
  m_atomic_bases.resize(cluster.size());
  m_atomic_words.resize(cluster.size());
  exchange_handshakes(port, peer_retry_policy);
}

RCQueuePair::RetryPolicy ReadChannel::peer_retry_policy_for(const system::NetworkInterface &interface) {
  // Patient but finite on a software device, whose responder stalls for milliseconds after a heavy load; fail-fast
  // on hardware. \see RCQueuePair::retry_policy_for
  const bool software_device = system::nic::is_software_rdma_device(interface.rdma_device_name());
  if (software_device) {
    Logger::get().info(
        "RDMA: the one-sided pairs to the peers run the software retry policy on {} ({} attempts of ~67 ms): a stall of its responder is not a peer's death, a dead peer errors out within half a second",
        interface.rdma_device_name(), RCQueuePair::SOFTWARE_PEER_RETRY_COUNT + 1);
  }
  return RCQueuePair::retry_policy_for(software_device);
}

void ReadChannel::create_peer_pairs(const net::RdmaPort &port) {
  // One RC queue pair per remote, put in INIT before the handshake so the queue pair numbers are valid to advertise.
  // The responder-side atomic flag follows the local device probe: a node that cannot execute a CAS must not accept
  // one. Every per-peer slot is indexed by the peer's position: sized by the cluster, self's slot empty.
  m_qps.resize(m_cluster.size());
  for (const auto &remote : m_cluster.remotes()) {
    RCQueuePair &pair = m_qps[remote.position().index()];
    pair = RCQueuePair::create(m_context.pd(), m_context.send_cq(), m_context.receive_cq(), READ_SEND_WR, 1);
    pair.init(port.port_index(), m_context.atomic_capable());
  }
}

void ReadChannel::create_loopback_pair(const net::RdmaPort &port) {
  // The loopback pair: the same port, connected to its own lid, gid and queue pair number. This node reaches its own
  // atomic plane through the network stack instead of a special-cased local branch. It takes part in no handshake,
  // so it is built before the blocking exchange.
  m_self_qp = RCQueuePair::create(m_context.pd(), m_context.send_cq(), m_context.receive_cq(), READ_SEND_WR, 1);
  m_self_qp->init(port.port_index(), true);
  // The patient retry policy, unlike the per-remote pairs. Those keep the fail-fast values because a peer really
  // can be dead and the caller blocks. This destination is this node, so a timeout would mean nothing but a transient
  // local stall, and it would be permanent. An RC pair that exhausts its retries goes to ERROR with no reset path,
  // costing the node its own replica for the rest of the run.
  const std::optional<net::GidAddress> &gid = port.gid();
  if (!gid.has_value()) {
    throw EnvironmentError(ErrorCode::NO_RDMA_PORT, "The RDMA port advertises no GID");
  }
  m_self_qp->connect_raw(port.lid(), gid->bytes().data(), m_self_qp->get()->qp_num, port.port_index(), port.gid_index(),
                         RCQueuePair::PATIENT_TIMEOUT, RCQueuePair::PATIENT_RETRY_COUNT,
                         RCQueuePair::PATIENT_RNR_RETRY);
}

std::uint32_t ReadChannel::advertised_words() const {
  // A node whose device cannot serve one-sided atomics advertises zero words. Its region is registered and its rkey
  // is valid, so the count is the only thing that can tell a peer "do not CAS me". The count tracks
  // `atomic_capable()`, the atomic_cap probe, not the registration (which succeeds regardless). The same flag
  // decides whether the queue pairs accept IBV_ACCESS_REMOTE_ATOMIC, so the advertisement and the responder never
  // disagree.
  //
  // A client (`Role::CLIENT`) advertises zero the same way: it hosts no replica, so no peer may post to its data words.
  // Zero already means "do not post here" on this wire, so the role costs no wire change beyond the record's role
  // byte. The atomic region stays allocated and registered on a client: it is node-local (about 3 KB) and the client
  // still initiates one-sided operations, which need its landing rings.
  const bool serves = m_context.atomic_capable() && m_cluster.local().role() == system::Role::MEMBER;
  return serves ? static_cast<std::uint32_t>(BaseContext::REGISTER_WORDS) : 0U;  // the plane minus the probe's word
}

void ReadChannel::exchange_handshakes(const net::RdmaPort &port, const RCQueuePair::RetryPolicy &peer_retry_policy) {
  // The second out-of-band handshake round (after the UC one): advertise each pair's queue pair number plus the
  // atomic word plane of this node, and connect on the peer's reply. Keyed on the position like everything else here:
  // the exchange sends slot p to the peer at position p, which is m_qps[p] by construction; self's slot carries
  // nothing.
  const std::uint32_t local_words = advertised_words();
  std::vector<ReadHandshake> outgoing(m_qps.size());
  for (const auto &remote : m_cluster.remotes()) {
    const std::size_t position = remote.position().index();
    ReadHandshake &slot = outgoing[position];
    slot.qpn = m_qps[position].get()->qp_num;
    slot.atomic_rkey = m_context.atomic_rkey();
    slot.atomic_base = static_cast<std::uint64_t>(m_context.atomic_base());
    slot.atomic_words = local_words;
  }
  std::vector<mem::ViewBuffer> outgoing_views;
  outgoing_views.reserve(outgoing.size());
  for (auto &payload : outgoing) {
    outgoing_views.emplace_back(mem::ViewBuffer::from(&payload));
  }

  discovery::exchange(
      m_cluster, outgoing_views, [&](const system::RemoteSystem &remote, const mem::ViewBuffer &remote_data) {
        ReadHandshake handshake{};
        std::memcpy(&handshake, remote_data.data(), sizeof(handshake));
        const std::size_t position = peer_position(remote.position());
        m_qps[position].connect(remote, handshake.qpn, port.port_index(), port.gid_index(), peer_retry_policy);
        m_atomic_rkeys[position] = handshake.atomic_rkey;
        m_atomic_bases[position] = static_cast<std::uintptr_t>(handshake.atomic_base);
        m_atomic_words[position] = handshake.atomic_words;
      });
}

std::optional<net::Position> ReadChannel::position_of_qpn(std::uint32_t local_qpn) const {
  for (std::size_t i = 0; i < m_qps.size(); ++i) {
    if (m_qps[i].get() != nullptr && m_qps[i].get()->qp_num == local_qpn) {
      return net::Position{static_cast<std::uint16_t>(i)};
    }
  }
  return std::nullopt;
}

std::size_t ReadChannel::peer_position(net::Position target) const {
  // The bound check and the null check make a position a slot of this channel. Self has no pair here, and a remote the
  // cluster gained after construction has none either.
  const net::Position position = target;
  if (!position.known() || position.index() >= m_qps.size() || m_qps[position.index()].get() == nullptr) {
    // The peer took no part in this channel's handshake, so it has no queue pair and no advertised plane. The error
    // names the channel, which an out-of-range subscript would not.
    throw LogicError(ErrorCode::UNKNOWN_POSITION, "RDMA read channel does not know this peer");
  }
  return position.index();
}

void ReadChannel::post_read(net::Position target, std::uintptr_t remote_address, std::uint32_t rkey,
                            std::size_t local_slot, std::size_t length) {
  const mem::ViewBuffer destination = m_arena.buffer<mem::BufferedArena::BufferType::LANDING>(local_slot);
  if (length > destination.size()) {
    throw ConfigError(ErrorCode::PAYLOAD_TOO_LARGE, "Passive read larger than the destination slot");
  }
  m_qps[peer_position(target)].post_read(reinterpret_cast<std::uintptr_t>(destination.data()), length,
                                         m_context.passive_lkey(),  // the slot is one of the landing area
                                         remote_address, rkey,
                                         WorkRequestID(WorkRequestID::READ, static_cast<std::uint16_t>(local_slot)));
}

RCQueuePair &ReadChannel::atomic_pair_for(net::Position target) {
  if (target == m_cluster.self()) {
    if (!m_self_qp.has_value()) {
      throw ConfigError(ErrorCode::PLANE_UNSUPPORTED, "One-sided atomics not supported");
    }
    return *m_self_qp;
  }
  return m_qps[peer_position(target)];
}

std::pair<std::uint32_t, std::uintptr_t> ReadChannel::atomic_target_of(net::Position target, std::size_t word) const {
  if (target == m_cluster.self()) {
    // This node's own plane, reached over the loopback pair. The keys are the local ones: to the NIC the loopback
    // pair is a peer like any other, so it must present a valid rkey.
    assert(word < BaseContext::ATOMIC_DATA_WORDS);
    return {m_context.atomic_rkey(), m_context.atomic_base() + (word * sizeof(std::uint64_t))};
  }
  return remote_atomic_info(target, word);
}

void ReadChannel::post_read_word(net::Position target, std::size_t word, std::uint64_t *landing,
                                 std::uint32_t landing_lkey, std::uint64_t wr_id) {
  const auto &[rkey, address] = atomic_target_of(target, word);
  atomic_pair_for(target).post_read(reinterpret_cast<std::uintptr_t>(landing), sizeof(std::uint64_t), landing_lkey,
                                    address, rkey, wr_id);
}

void ReadChannel::post_cas_word(net::Position target, std::size_t word, std::uint64_t compare, std::uint64_t swap,
                                std::uint64_t *landing, std::uint32_t landing_lkey, std::uint64_t wr_id) {
  const auto &[rkey, address] = atomic_target_of(target, word);
  atomic_pair_for(target).post_cas(reinterpret_cast<std::uintptr_t>(landing), landing_lkey, address, rkey, compare,
                                   swap, wr_id);
}

void ReadChannel::post_write_word(net::Position target, std::size_t word, const std::uint64_t *source,
                                  std::uint32_t source_lkey, std::uint64_t wr_id) {
  const auto &[rkey, address] = atomic_target_of(target, word);
  atomic_pair_for(target).post_write(reinterpret_cast<std::uintptr_t>(source), sizeof(std::uint64_t), source_lkey,
                                     address, rkey, wr_id);
}

std::pair<std::uint32_t, std::uintptr_t> ReadChannel::remote_atomic_info(net::Position target, std::size_t word) const {
  // The bound is the count the peer advertised, not this node's constant. A word past the peer's plane would resolve
  // into its landing words and corrupt another initiator's result. A peer that advertised zero would otherwise hand
  // back a plausible key and address.
  const std::size_t position = peer_position(target);
  assert(word < m_atomic_words[position]);
  return {m_atomic_rkeys[position], m_atomic_bases[position] + (word * sizeof(std::uint64_t))};
}

std::uint32_t ReadChannel::remote_atomic_words(net::Position target) const {
  return m_atomic_words[peer_position(target)];
}

}  // namespace commpass::backends::rdma
