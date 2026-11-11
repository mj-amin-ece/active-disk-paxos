#include "backends/rdma/queue_pair/uc_queue_pair.h"

#include "backends/rdma/ibutils.h"
#include "utils/error.h"

#include <cerrno>
#include <cstdint>
#include <cstring>

/*
 * The verbs of the UC pair (layer 7, backends/rdma): the two creations (with its own receive queue, with the shared
 * one), INIT, the connection, the two posts. The connection is RTR with the peer's address, then RTS. The header
 * carries the contract.
 */

namespace commpass::backends::rdma {

UCQueuePair UCQueuePair::create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                std::size_t send_wr, std::size_t receive_wr) {
  struct ibv_qp_init_attr attr{};
  attr.send_cq = send_cq.get();
  attr.recv_cq = receive_cq.get();
  attr.qp_type = IBV_QPT_UC;
  attr.cap.max_send_wr = send_wr;
  attr.cap.max_recv_wr = receive_wr;
  attr.cap.max_send_sge = 1;
  attr.cap.max_recv_sge = 1;
  attr.sq_sig_all = 0;

  ibv_qp *const pair = ibv_create_qp(pd, &attr);
  if (pair == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create the UC queue pair");
  }
  return UCQueuePair(pair);
}

UCQueuePair UCQueuePair::create_with_srq(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                         std::size_t send_wr, struct ibv_srq *srq) {
  struct ibv_qp_init_attr attr{};
  attr.send_cq = send_cq.get();
  attr.recv_cq = receive_cq.get();
  attr.qp_type = IBV_QPT_UC;
  attr.cap.max_send_wr = send_wr;
  attr.cap.max_send_sge = 1;
  attr.sq_sig_all = 0;
  attr.srq = srq;

  ibv_qp *const pair = ibv_create_qp(pd, &attr);
  if (pair == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create the UC queue pair on the shared receive queue");
  }
  return UCQueuePair(pair);
}

UCQueuePair &UCQueuePair::init(std::size_t port_num) {
  struct ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_INIT;
  attr.pkey_index = 0;
  attr.port_num = port_num;
  attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE;
  if (ibv_modify_qp(get(), &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to modify queue pair to INIT");
  }
  return *this;
}

/**
 * RTR carries the peer's address (its LID and GID in the address vector, its queue pair number) and the path MTU,
 * the local port's active MTU. RTS carries the starting packet sequence number. A failed transition names the verbs
 * return code and errno in its message: the two are what a driver's refusal leaves to read.
 */
UCQueuePair &UCQueuePair::connect(const system::RemoteSystem &remote, std::uint32_t remote_qpn, std::uint32_t port_num,
                                  std::uint8_t sgid_index) {
  struct ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_RTR;
  // The path MTU is the local port's active MTU (ibutils::active_mtu: 1024 when the query fails). The kernel rejects
  // RTR when path_mtu exceeds active_mtu (EINVAL), and on a multi-port VPI card the two ports can advertise different
  // MTUs (IB 4096 against RoCE 1024).
  attr.path_mtu = active_mtu(get() != nullptr ? get()->context : nullptr, static_cast<std::uint8_t>(port_num));
  attr.dest_qp_num = remote_qpn;
  attr.rq_psn = DEFAULT_PSN;

  struct ibv_ah_attr ah_attr{};
  ah_attr.is_global = 1;
  ah_attr.dlid = remote.interface().default_rdma_port().lid();
  ah_attr.sl = 0;
  ah_attr.src_path_bits = 0;
  ah_attr.port_num = port_num;
  memcpy(ah_attr.grh.dgid.raw, remote.interface().default_gid().bytes().data(), sizeof(ah_attr.grh.dgid.raw));
  ah_attr.grh.flow_label = 0;
  // Source GID index selected at discovery (RoCEv2 preferred on RoCE ports).
  ah_attr.grh.sgid_index = sgid_index;
  // hop_limit becomes the IPv4 TTL or the IPv6 hop limit for RoCEv2; 1 would be dropped at the first L3 hop. The
  // conventional default of 64 is harmless on a fabric of one subnet.
  ah_attr.grh.hop_limit = 64;

  attr.ah_attr = ah_attr;

  if (const int rc =
          ibv_modify_qp(get(), &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN);
      rc != 0) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::VERBS_SETUP,
                           std::string("Failed to modify queue pair to RTR: rc=") + std::to_string(rc)
                               + " errno=" + std::to_string(error) + " (" + std::strerror(error)
                               + ") dlid=" + std::to_string(ah_attr.dlid) + " remote_qpn=" + std::to_string(remote_qpn)
                               + " path_mtu=" + std::to_string(static_cast<int>(attr.path_mtu)));
  }

  attr.qp_state = IBV_QPS_RTS;
  attr.sq_psn = DEFAULT_PSN;

  if (const int rc = ibv_modify_qp(get(), &attr, IBV_QP_STATE | IBV_QP_SQ_PSN); rc != 0) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::VERBS_SETUP,
                           std::string("Failed to modify queue pair to RTS: rc=") + std::to_string(rc)
                               + " errno=" + std::to_string(error) + " (" + std::strerror(error) + ")");
  }

  return *this;
}

bool UCQueuePair::post_send(std::uintptr_t address, std::size_t length, std::uint32_t lkey, WorkRequestID id,
                            int flags) {
  struct ibv_sge sge{};
  sge.addr = address;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_send_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;
  wr.opcode = IBV_WR_SEND;
  wr.send_flags = flags;

  struct ibv_send_wr *bad_wr = nullptr;
  // A refused post (the queue full, the pair dead) is the caller's drop, not a throw.
  return ibv_post_send(get(), &wr, &bad_wr) == 0;
}

void UCQueuePair::post_receive(std::uintptr_t address, std::size_t length, std::uint32_t lkey, WorkRequestID id) {
  struct ibv_sge sge{};
  sge.addr = address;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_recv_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = nullptr;
  if (ibv_post_recv(get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post receive work request");
  }
}

}  // namespace commpass::backends::rdma
