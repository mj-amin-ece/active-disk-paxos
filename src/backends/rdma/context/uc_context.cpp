#include "backends/rdma/context/uc_context.h"

#include "discovery/bootstrap.h"
#include "utils/error.h"

#include <cstdint>
#include <cstring>

/*
 * The paths of the UC context (layer 7, backends/rdma): the construction with its handshake round, the receive
 * posted on the shared queue, the send on the peer's pair. Then a completion resolved to its sender by the pair it
 * arrived on, the one-sided write and the peer's landing address. The header carries the contract.
 */

namespace commpass::backends::rdma {

namespace {
// The payload a peer gets in the UC handshake, in wire order. First the 4-byte number of this node's pair for that
// peer. Then the 4-byte key and the 8-byte start address of the landing area, the same for every peer. The three go in
// one exchange: with a round each, a peer's late reply to one round could be taken for the next round's.
struct UcHandshake {
  std::uint32_t qpn;
  std::uint32_t rkey;
  std::uintptr_t landing_area_start;
} __attribute__((packed));

// The rounds are told apart by their payload sizes alone (base_context.h): this struct must be its round's size.
static_assert(sizeof(UcHandshake) == UC_HANDSHAKE_BYTES,
              "the UC handshake is 16 bytes on the wire; 4 and 20 belong to the UD and READ rounds");
}  // namespace

/**
 * The shared receive queue first, then one pair per peer put in INIT (its number is what the handshake advertises).
 * The handshake is sent to every peer at once (slot p to the peer at position p). Each pair is connected on its
 * peer's reply and the peer's landing key and address kept. Last, the receive area is posted but for the multicast
 * slots.
 */
UCContext::UCContext(const system::Cluster &cluster, const system::NetworkInterface &interface,
                     mem::BufferedArena &arena, std::optional<unsigned> completion_vector)
    : BaseContext(cluster, interface, arena, completion_vector) {
  struct ibv_srq_init_attr srq_init_attr{};
  srq_init_attr.attr.max_wr = static_cast<std::uint32_t>(m_arena.receive_slots());
  srq_init_attr.attr.max_sge = 1;
  m_srq.reset(ibv_create_srq(m_pd.get(), &srq_init_attr));
  if (!m_srq) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create shared receive queue");
  }

  // One queue pair per remote, at the remote's position. Every per-peer table below (m_queue_pairs, m_rkeys,
  // m_remote_passive_buffer_start) is sized by the cluster and indexed by position, self's slot empty.
  m_queue_pairs.resize(cluster.size());
  for (const auto &remote : cluster.remotes()) {
    UCQueuePair &pair = m_queue_pairs[remote.position().index()];
    pair = UCQueuePair::create_with_srq(m_pd.get(), m_send_cq, m_receive_cq, static_cast<int>(m_arena.send_slots()),
                                        m_srq.get());
    pair.init(interface.default_rdma_port().port_index());
  }

  m_rkeys.resize(cluster.size());
  m_remote_passive_buffer_start.resize(cluster.size());
  // The landing area's key alone: a peer can reach no other byte of this node.
  const std::uint32_t local_rkey = passive_rkey();
  const auto local_landing_start =
      reinterpret_cast<std::uintptr_t>(arena.buffer<mem::BufferedArena::BufferType::LANDING>(0).data());

  // One outgoing payload per position: this node's pair number for that peer, then its landing key and start address.
  // The exchange sends slot p to the peer at position p, the index the pairs are stored under. So slot p advertises
  // the pair built for that peer.
  std::vector<UcHandshake> outgoing(cluster.size());
  for (const auto &remote : cluster.remotes()) {
    UcHandshake &slot = outgoing[remote.position().index()];
    slot.qpn = m_queue_pairs[remote.position().index()].get()->qp_num;
    slot.rkey = local_rkey;
    slot.landing_area_start = local_landing_start;
  }
  std::vector<mem::ViewBuffer> outgoing_views;
  outgoing_views.reserve(outgoing.size());
  for (auto &payload : outgoing) {
    outgoing_views.emplace_back(mem::ViewBuffer::from(&payload));
  }

  discovery::exchange(
      m_cluster, outgoing_views, [&](const system::RemoteSystem &remote, const mem::ViewBuffer &remote_data) {
        UcHandshake handshake{};
        std::memcpy(&handshake, remote_data.data(), sizeof(handshake));
        const std::size_t position = remote.position().index();
        m_queue_pairs[position].connect(remote, handshake.qpn, interface.default_rdma_port().port_index(),
                                        interface.default_rdma_port().gid_index());
        m_local_qpn_to_remote_pos[m_queue_pairs[position].get()->qp_num] = position;
        m_rkeys[position] = handshake.rkey;
        m_remote_passive_buffer_start[position] = handshake.landing_area_start;
      });

  // The top `multicast_receive_slots()` of the RECEIVE area belong to the backend's multicast queue pair; the rest is
  // posted to the shared receive queue.
  for (std::size_t i = 0; i < m_arena.receive_slots() - multicast_receive_slots(); ++i) {
    create_receive_request(i);
  }
}

/** A receive goes on the shared receive queue: whichever peer's pair the frame arrives on, the slot is one of the
 * area's. */
void UCContext::post_receive(const mem::ViewBuffer &buffer, WorkRequestID id) {
  struct ibv_sge sge{};
  sge.addr = reinterpret_cast<std::uintptr_t>(buffer.data());
  sge.length = buffer.size();
  sge.lkey = m_mr->lkey;

  struct ibv_recv_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = nullptr;
  if (ibv_post_srq_recv(m_srq.get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post receive work request");
  }
}

bool UCContext::post_send(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) {
  const auto address = reinterpret_cast<std::uintptr_t>(buffer.data());
  return m_queue_pairs[peer.index()].post_send(address, buffer.size(), m_mr->lkey, id, m_send_flags);
}

std::optional<BaseContext::Received> UCContext::received(const ibv_wc &completion, mem::ViewBuffer &&buffer) {
  // The sender of a UC completion is the queue pair it arrived on, always one of this context's. The map gives the
  // position of that pair's peer.
  const std::size_t position = m_local_qpn_to_remote_pos.at(completion.qp_num);
  return Received{.sender = net::Position{static_cast<std::uint16_t>(position)},
                  .packet = net::Packet<mem::ViewBuffer>(std::move(buffer), Headers::size)};
}

/** The write's work request names the SEND slot (SEND, not a one-sided kind): the drain releases it as a send's. */
void UCContext::post_write(net::Position peer, std::uintptr_t remote_address, std::uint32_t remote_rkey,
                           const mem::ViewBuffer &buffer, std::size_t slot) {
  struct ibv_sge sge{};
  sge.addr = reinterpret_cast<std::uintptr_t>(buffer.data());
  sge.length = buffer.size();
  sge.lkey = m_mr->lkey;

  struct ibv_send_wr wr{};
  // A constant wr_id would decode as one slot, released twice once two write completions land at one drain.
  wr.wr_id = WorkRequestID(WorkRequestID::SEND, static_cast<std::uint16_t>(slot));
  wr.sg_list = &sge;
  wr.num_sge = 1;
  wr.opcode = IBV_WR_RDMA_WRITE;
  wr.send_flags = m_send_flags;
  wr.wr.rdma.remote_addr = remote_address;
  wr.wr.rdma.rkey = remote_rkey;

  struct ibv_send_wr *bad_wr = nullptr;
  if (ibv_post_send(m_queue_pairs[peer.index()].get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post write work request");
  }
}

std::pair<std::uint32_t, std::uintptr_t> UCContext::remote_passive_info(net::Position peer, std::size_t slot) const {
  const std::size_t position = peer.index();
  // The slots on their stride: every node's arena has the layout.
  return {m_rkeys[position], m_remote_passive_buffer_start[position] + (slot * m_arena.stride())};
}
}  // namespace commpass::backends::rdma
