#include "backends/rdma/queue_pair/rc_queue_pair.h"

#include "backends/rdma/context/base_context.h"
#include "backends/rdma/ibutils.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <cerrno>
#include <cstdint>
#include <cstring>

/*
 * The verbs of the RC pair (layer 7, backends/rdma): the creation, INIT with the responder's access rights, the
 * connection, and the three one-sided posts. The connection is RTR with the peer's address and the one-sided depth it
 * may serve, then RTS with the requester's retry policy and the depth it may initiate. The header carries the
 * contract.
 */

namespace commpass::backends::rdma {

RCQueuePair RCQueuePair::create(struct ibv_pd *pd, CompletionQueue &send_cq, CompletionQueue &receive_cq,
                                std::size_t send_wr, std::size_t receive_wr) {
  struct ibv_qp_init_attr attr{};
  attr.send_cq = send_cq.get();
  attr.recv_cq = receive_cq.get();
  attr.qp_type = IBV_QPT_RC;
  attr.cap.max_send_wr = send_wr;
  attr.cap.max_recv_wr = receive_wr;
  attr.cap.max_send_sge = 1;
  attr.cap.max_recv_sge = 1;
  attr.sq_sig_all = 0;

  ibv_qp *const pair = ibv_create_qp(pd, &attr);
  if (pair == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create the RC queue pair");
  }
  return RCQueuePair(pair);
}

RCQueuePair &RCQueuePair::init(std::size_t port_num, bool remote_atomic) {
  struct ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_INIT;
  attr.pkey_index = 0;
  attr.port_num = port_num;
  // The responder side of one-sided operations: the paired remote may READ and WRITE through this queue pair.
  // IBV_ACCESS_REMOTE_ATOMIC is added only when the device can serve atomics: accepting a CAS the hardware cannot
  // execute takes this queue pair down.
  attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
  if (remote_atomic) {
    attr.qp_access_flags |= IBV_ACCESS_REMOTE_ATOMIC;
  }
  if (ibv_modify_qp(get(), &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to modify RC queue pair to INIT");
  }
  return *this;
}

RCQueuePair &RCQueuePair::connect(const system::RemoteSystem &remote, std::uint32_t remote_qpn, std::uint32_t port_num,
                                  std::uint8_t sgid_index, const RetryPolicy &retry_policy) {
  const auto &dest = remote.interface().default_rdma_port();
  // `default_gid` refuses a record whose port advertises no GID, by code.
  return connect_raw(dest.lid(), remote.interface().default_gid().bytes().data(), remote_qpn, port_num, sgid_index,
                     retry_policy.timeout, retry_policy.retry_cnt, retry_policy.rnr_retry);
}

/**
 * The depth of outstanding one-sided operations is queried from the device and bounded per side. RTR carries the
 * peer's address and the responder's depth. RTS carries the retry policy of the caller (fail-fast towards a peer,
 * patient towards this node itself) and the requester's depth.
 */
RCQueuePair &RCQueuePair::connect_raw(std::uint16_t dlid, const std::uint8_t *dgid16, std::uint32_t remote_qpn,
                                      std::uint32_t port_num, std::uint8_t sgid_index, std::uint8_t timeout,
                                      std::uint8_t retry_cnt, std::uint8_t rnr_retry) {
  // The depth both ways is the landing ring's slots per target. As many one-sided operations to one peer are then in
  // flight together as the ring holds, where a depth of one would serialise them. The device's limits bound it, each
  // on the side it governs (\see one_sided_depths). A device below the ring's depth is logged and takes its own.
  Depths depths{BaseContext::ATOMIC_SLOTS_PER_TARGET, BaseContext::ATOMIC_SLOTS_PER_TARGET};
  if (ibv_device_attr device{}; get() != nullptr && ibv_query_device(get()->context, &device) == 0) {
    depths =
        one_sided_depths(static_cast<std::uint32_t>(device.max_qp_rd_atom),
                         static_cast<std::uint32_t>(device.max_qp_init_rd_atom), BaseContext::ATOMIC_SLOTS_PER_TARGET);
    if (depths.responder < BaseContext::ATOMIC_SLOTS_PER_TARGET
        || depths.requester < BaseContext::ATOMIC_SLOTS_PER_TARGET) {
      Logger::get().debug(
          "RDMA: the device bounds the one-sided depth per pair to {} (responder) / {} (requester); the landing ring has {} slots per target",
          depths.responder, depths.requester, BaseContext::ATOMIC_SLOTS_PER_TARGET);
    }
  }
  const std::uint8_t responder_depth = depths.responder;
  const std::uint8_t requester_depth = depths.requester;

  struct ibv_qp_attr attr{};
  attr.qp_state = IBV_QPS_RTR;
  // The local port's active MTU is the ceiling (ibutils::active_mtu: 1024 when the query fails).
  attr.path_mtu = active_mtu(get() != nullptr ? get()->context : nullptr, static_cast<std::uint8_t>(port_num));
  attr.dest_qp_num = remote_qpn;
  attr.rq_psn = DEFAULT_PSN;
  // RC-specific responder attributes: the incoming one-sided depth and the conventional minimum RNR NAK timer.
  attr.max_dest_rd_atomic = responder_depth;
  attr.min_rnr_timer = MIN_RNR_TIMER_CODE;

  struct ibv_ah_attr ah_attr{};
  ah_attr.is_global = 1;
  ah_attr.dlid = dlid;
  ah_attr.sl = 0;
  ah_attr.src_path_bits = 0;
  ah_attr.port_num = port_num;
  memcpy(ah_attr.grh.dgid.raw, dgid16, sizeof(ah_attr.grh.dgid.raw));
  ah_attr.grh.flow_label = 0;
  ah_attr.grh.sgid_index = sgid_index;
  ah_attr.grh.hop_limit = 64;
  attr.ah_attr = ah_attr;

  if (const int rc = ibv_modify_qp(get(), &attr,
                                   IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN
                                       | IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER);
      rc != 0) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::VERBS_SETUP,
                           std::string("Failed to modify RC queue pair to RTR: rc=") + std::to_string(rc)
                               + " errno=" + std::to_string(error) + " (" + std::strerror(error) + ") dlid="
                               + std::to_string(ah_attr.dlid) + " remote_qpn=" + std::to_string(remote_qpn));
  }

  struct ibv_qp_attr rts_attr{};
  rts_attr.qp_state = IBV_QPS_RTS;
  rts_attr.sq_psn = DEFAULT_PSN;
  // The requester's retry knobs are the caller's choice (\see FAILFAST_TIMEOUT, PATIENT_TIMEOUT).
  rts_attr.timeout = timeout;
  rts_attr.retry_cnt = retry_cnt;
  rts_attr.rnr_retry = rnr_retry;
  rts_attr.max_rd_atomic = requester_depth;  // the outgoing one-sided depth

  if (const int rc = ibv_modify_qp(get(), &rts_attr,
                                   IBV_QP_STATE | IBV_QP_SQ_PSN | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY
                                       | IBV_QP_MAX_QP_RD_ATOMIC);
      rc != 0) {
    const int error = errno;
    throw EnvironmentError(ErrorCode::VERBS_SETUP,
                           std::string("Failed to modify RC queue pair to RTS: rc=") + std::to_string(rc)
                               + " errno=" + std::to_string(error) + " (" + std::strerror(error) + ")");
  }

  return *this;
}

// The three posts below share no helper: each fills a work request of its own opcode (READ, CAS, WRITE) and its
// own fields. A generic post would hide which fields each needs behind arguments most posts leave empty.
void RCQueuePair::post_read(std::uintptr_t local_address, std::size_t length, std::uint32_t lkey,
                            std::uintptr_t remote_address, std::uint32_t rkey, std::uint64_t id) {
  struct ibv_sge sge{};
  sge.addr = local_address;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_send_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;
  wr.opcode = IBV_WR_RDMA_READ;
  wr.send_flags = IBV_SEND_SIGNALED;
  wr.wr.rdma.remote_addr = remote_address;
  wr.wr.rdma.rkey = rkey;

  struct ibv_send_wr *bad_wr = nullptr;
  if (ibv_post_send(get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post RDMA READ work request");
  }
}

void RCQueuePair::post_cas(std::uintptr_t local_address, std::uint32_t lkey, std::uintptr_t remote_address,
                           std::uint32_t rkey, std::uint64_t compare, std::uint64_t swap, std::uint64_t id) {
  struct ibv_sge sge{};
  sge.addr = local_address;  // the value the responder found lands here
  sge.length = sizeof(std::uint64_t);
  sge.lkey = lkey;

  struct ibv_send_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;
  wr.opcode = IBV_WR_ATOMIC_CMP_AND_SWP;
  wr.send_flags = IBV_SEND_SIGNALED;
  wr.wr.atomic.remote_addr = remote_address;  // must be 8-byte aligned
  wr.wr.atomic.rkey = rkey;
  wr.wr.atomic.compare_add = compare;
  wr.wr.atomic.swap = swap;

  struct ibv_send_wr *bad_wr = nullptr;
  if (ibv_post_send(get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post RDMA CAS work request");
  }
}

void RCQueuePair::post_write(std::uintptr_t local_address, std::size_t length, std::uint32_t lkey,
                             std::uintptr_t remote_address, std::uint32_t rkey, std::uint64_t id) {
  struct ibv_sge sge{};
  sge.addr = local_address;
  sge.length = length;
  sge.lkey = lkey;

  struct ibv_send_wr wr{};
  wr.wr_id = id;
  wr.sg_list = &sge;
  wr.num_sge = 1;
  wr.opcode = IBV_WR_RDMA_WRITE;
  wr.send_flags = IBV_SEND_SIGNALED;
  wr.wr.rdma.remote_addr = remote_address;
  wr.wr.rdma.rkey = rkey;

  struct ibv_send_wr *bad_wr = nullptr;
  if (ibv_post_send(get(), &wr, &bad_wr) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POST, "Failed to post RDMA WRITE work request");
  }
}

}  // namespace commpass::backends::rdma
