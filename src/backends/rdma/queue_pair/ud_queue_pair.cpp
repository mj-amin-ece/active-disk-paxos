#include "backends/rdma/queue_pair/ud_queue_pair.h"

#include "utils/error.h"
#include "utils/logger.h"

#include <cstdint>
#include <cstring>

/*
 * The queue pairs' shared deleter and the UD pair's verbs (layer 7, backends/rdma): the creation, the three state
 * transitions and the two posts. The header carries the contract.
 */

namespace commpass::backends::rdma {

void QueuePairDeleter::operator()(ibv_qp *pair) const noexcept {
  if (pair == nullptr) {
    return;
  }
  if (const int rc = ibv_destroy_qp(pair); rc != 0) {
    Logger::get().warning("RDMA: ibv_destroy_qp failed: {} (the queue pair leaks)", std::strerror(rc));
  }
}

UDQueuePair UDQueuePair::create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                std::size_t send_wr, std::size_t receive_wr) {
  ibv_qp_init_attr qp_init_attr = {};
  qp_init_attr.send_cq = send_cq.get();
  qp_init_attr.recv_cq = receive_cq.get();
  qp_init_attr.qp_type = IBV_QPT_UD;
  qp_init_attr.cap.max_send_wr = send_wr;
  qp_init_attr.cap.max_recv_wr = receive_wr;
  qp_init_attr.cap.max_send_sge = 1;
  qp_init_attr.cap.max_recv_sge = 1;

  ibv_qp *const pair = ibv_create_qp(pd, &qp_init_attr);
  if (pair == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create the UD queue pair");
  }
  return UDQueuePair(pair);
}

UDQueuePair &UDQueuePair::init(std::size_t port_num) {
  struct ibv_qp_attr qp_attr = {};
  qp_attr.qp_state = IBV_QPS_INIT;
  qp_attr.pkey_index = 0;
  qp_attr.port_num = port_num;
  qp_attr.qkey = QKEY;
  if (ibv_modify_qp(get(), &qp_attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to modify queue pair to INIT state");
  }
  return *this;
}

UDQueuePair &UDQueuePair::rtr() {
  struct ibv_qp_attr qp_attr = {};
  qp_attr.qp_state = IBV_QPS_RTR;
  if (ibv_modify_qp(get(), &qp_attr, IBV_QP_STATE) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to modify queue pair to RTR state");
  }
  return *this;
}

UDQueuePair &UDQueuePair::rts() {
  struct ibv_qp_attr qp_attr = {};
  qp_attr.qp_state = IBV_QPS_RTS;
  qp_attr.sq_psn = DEFAULT_PSN;
  if (ibv_modify_qp(get(), &qp_attr, IBV_QP_STATE | IBV_QP_SQ_PSN) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to modify queue pair to RTS state");
  }
  return *this;
}

bool UDQueuePair::post_send(std::uintptr_t pointer, std::size_t length, std::uint32_t lkey, std::uint64_t wrid,
                            int flags, struct ibv_ah *address_handle, int remote_qpn) {
  struct ibv_sge sge{};
  sge.addr = pointer;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_send_wr send_wr{};
  send_wr.wr_id = wrid;
  send_wr.sg_list = &sge;
  send_wr.num_sge = 1;
  send_wr.opcode = IBV_WR_SEND;
  send_wr.send_flags = flags;
  send_wr.wr.ud.ah = address_handle;
  send_wr.wr.ud.remote_qpn = remote_qpn;
  send_wr.wr.ud.remote_qkey = QKEY;

  struct ibv_send_wr *bad_wr = nullptr;
  return ibv_post_send(get(), &send_wr, &bad_wr) == 0;  // a refused post is the caller's drop, not a throw
}

void UDQueuePair::post_receive(std::uintptr_t pointer, std::size_t length, std::uint32_t lkey, std::uint64_t wrid) {
  struct ibv_sge sge = {};
  sge.addr = pointer;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_recv_wr receive_wr = {};
  receive_wr.wr_id = wrid;
  receive_wr.sg_list = &sge;
  receive_wr.num_sge = 1;

  struct ibv_recv_wr *bad_wr = nullptr;
  if (ibv_post_recv(get(), &receive_wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post receive work request");
  }
}

}  // namespace commpass::backends::rdma
