#pragma once

#include "backends/rdma/completion_queue.h"
#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/ud_queue_pair.h"
#include "mem/buffer.h"
#include "mem/buffered_arena.h"
#include "net/frame.h"
#include "net/header/gr_header.h"
#include "net/packet.h"
#include "system/nic/network_interface.h"

#include <cassert>
#include <cstdint>
#include <infiniband/verbs.h>
#include <memory>
#include <optional>
#include <unordered_map>

/*
 * The UD context (layer 7, backends/rdma): a two-sided data path over one unreliable datagram queue pair. Each peer
 * is reached through its address handle and the pair number it announced in the QPN round. Dormant: no backend
 * builds it, since the data path is the UC context's. It is kept as the datagram alternative, with its round's size
 * reserved.
 */

namespace commpass::backends::rdma {

/** The context of the UD (unreliable datagram) transport: one queue pair, and an address handle per peer. */
class UDContext : public BaseContext {
 private:
  /**
   * A queue pair number is 24 bits; all ones is the number the specification reserves for multicast datagrams. So a
   * peer the QPN round has not filled in yet can never be addressed as a unicast pair.
   */
  static constexpr std::uint32_t QPN_UNSET = 0xFFFFFF;

  /** How a peer is reached: its address handle and the number of its queue pair. */
  struct RemoteInfo {
    std::unique_ptr<ibv_ah, decltype(&ibv_destroy_ah)> ah;
    std::uint32_t qpn;

    /** The handle (built from the peer's record) and the number (from the round; `QPN_UNSET` until then). */
    RemoteInfo(std::unique_ptr<ibv_ah, decltype(&ibv_destroy_ah)> address_handle, std::uint32_t number)
        : ah(std::move(address_handle)), qpn(number) {}
  };

  /** How each peer is reached, indexed by the peer's position; sized by the cluster, self's slot unused. */
  std::vector<RemoteInfo> m_remote_info;

  /**
   * The peer at each queue pair number, from the QPN round. A UD completion carries the sender's QPN (`wc.src_qp`),
   * which names the process. The GRH's source GID names only the host: two processes on one host share it.
   */
  std::unordered_map<std::uint32_t, std::size_t> m_position_by_qpn;

  /** The one UD queue pair of the context: every peer is reached through it with its address handle. */
  UDQueuePair m_qp;

  void post_receive(const mem::ViewBuffer &buffer, WorkRequestID id) override;
  bool post_send(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) override;

 public:
  using Headers = net::HeadersTuple<net::GRHeader, net::FrameHeader>;

  /**
   * Build the base context, take the one pair to RTS and create an address handle per peer. The QPN round then
   * exchanges the pair numbers, and every receive slot is posted.
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses a resource.
   */
  UDContext(const system::Cluster &cluster, const system::NetworkInterface &interface, mem::BufferedArena &arena,
            std::optional<unsigned> completion_vector = std::nullopt);

  /**
   * Resolve a receive completion to its sender and its packet: the sender is the peer whose queue pair the completion
   * names, and the packet carries a GRH.
   * \return nothing when `wc.src_qp` is no peer's queue pair (a datagram from outside the cluster: the dispatcher
   * drops and counts it).
   */
  std::optional<Received> received(const ibv_wc &completion, mem::ViewBuffer &&buffer) override;
};

}  // namespace commpass::backends::rdma
