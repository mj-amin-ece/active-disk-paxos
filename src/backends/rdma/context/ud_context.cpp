#include "backends/rdma/context/ud_context.h"

#include "discovery/bootstrap.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <stdexcept>

/*
 * The paths of the UD context (layer 7, backends/rdma): the one pair taken to RTS, an address handle per peer, the
 * QPN round, the receives posted. Then a send to a peer's handle and number, and a completion resolved to its sender
 * by the pair number it carries. The header carries the contract.
 */

namespace commpass::backends::rdma {

UDContext::UDContext(const system::Cluster &cluster, const system::NetworkInterface &interface,
                     mem::BufferedArena &arena, std::optional<unsigned> completion_vector)
    : BaseContext(cluster, interface, arena, completion_vector),
      m_qp(UDQueuePair::create(m_pd.get(), m_send_cq, m_receive_cq, static_cast<int>(arena.send_slots()),
                               static_cast<int>(arena.receive_slots()))) {
  // The one pair goes to RTS at once: a datagram pair connects to nobody.
  m_qp.init(interface.default_rdma_port().port_index()).rtr().rts();

  // One address handle per remote, at the remote's position; self's slot stays empty.
  m_remote_info.reserve(m_cluster.size());
  for (std::size_t i = 0; i < m_cluster.size(); ++i) {
    m_remote_info.emplace_back(RemoteInfo({nullptr, ibv_destroy_ah}, QPN_UNSET));
  }

  for (const auto &remote : m_cluster.remotes()) {
    struct ibv_ah_attr ah_attr{};
    ah_attr.is_global = 1;
    memcpy(ah_attr.grh.dgid.raw, remote.interface().default_gid().bytes().data(), sizeof(ah_attr.grh.dgid.raw));
    ah_attr.grh.flow_label = 0;
    // Local source GID index selected at discovery (RoCEv2 preferred on RoCE).
    ah_attr.grh.sgid_index = interface.default_rdma_port().gid_index();
    ah_attr.grh.hop_limit = 64;
    ah_attr.dlid = remote.interface().default_rdma_port().lid();
    ah_attr.sl = PRIORITY;
    ah_attr.src_path_bits = 0;
    // port_num is the local outbound port, the one whose GID table sgid_index indexes. The remote's port number may
    // differ on hosts cabled differently.
    ah_attr.port_num = interface.default_rdma_port().port_index();

    auto &info = m_remote_info[remote.position().index()];
    info.ah.reset(ibv_create_ah(m_pd.get(), &ah_attr));
    if (!info.ah) {
      throw EnvironmentError(ErrorCode::VERBS_SETUP,
                             fmt::format("Failed to create address handle: {}", std::strerror(errno)));
    }
  }

  // The QPN round. The rounds are told apart by their payload sizes alone (base_context.h): this round's size is
  // reserved for it, dormant as the context is.
  std::uint32_t local_qpn = m_qp.get()->qp_num;
  static_assert(sizeof(local_qpn) == UD_QPN_ROUND_BYTES,
                "the UD QPN round is 4 bytes; 16 and 20 belong to the UC and READ rounds");
  discovery::exchange(m_cluster, mem::ViewBuffer::from(&local_qpn),
                      [&](const system::RemoteSystem &remote, const mem::ViewBuffer &remote_data) {
                        const std::uint32_t remote_qpn = remote_data.get<std::uint32_t>(0);
                        const std::size_t position = remote.position().index();
                        m_remote_info.at(position).qpn = remote_qpn;
                        m_position_by_qpn[remote_qpn] = position;
                      });

  for (std::size_t i = 0; i < m_arena.receive_slots(); ++i) {
    create_receive_request(i);
  }
}

void UDContext::post_receive(const mem::ViewBuffer &buffer, WorkRequestID id) {
  const auto address = reinterpret_cast<std::uintptr_t>(buffer.data());
  m_qp.post_receive(address, buffer.size(), m_mr->lkey, id);
}

bool UDContext::post_send(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) {
  // The buffer's first bytes hold the GRH a received datagram carries; a send starts after it.
  auto payload = buffer.slice(net::GRHeader::size, buffer.size() - net::GRHeader::size);
  const auto &remote_info = m_remote_info.at(peer.index());
  return m_qp.post_send(reinterpret_cast<std::uintptr_t>(payload.data()), payload.size(), m_mr->lkey, id, m_send_flags,
                        remote_info.ah.get(), remote_info.qpn);
}

std::optional<BaseContext::Received> UDContext::received(const ibv_wc &completion, mem::ViewBuffer &&buffer) {
  auto packet = net::Packet<mem::ViewBuffer>::create<Headers>(buffer);
  // The sender is the queue pair the completion names (\see m_position_by_qpn), not the GRH's source GID. The GRH that
  // rxe synthesizes need not carry the GID the record chose. A datagram from a pair nobody announced is a stranger's:
  // no frame, never an exception out of the loop.
  const auto found = m_position_by_qpn.find(completion.src_qp);
  if (found == m_position_by_qpn.end()) {
    Logger::get().debug("UD datagram from an unknown queue pair {} (GRH source GID {}) dropped", completion.src_qp,
                        packet.get_header<net::GRHeader, net::HeadersTuple<net::GRHeader>>().source().to_string());
    return std::nullopt;
  }
  return Received{.sender = net::Position{static_cast<std::uint16_t>(found->second)}, .packet = packet};
}
}  // namespace commpass::backends::rdma
