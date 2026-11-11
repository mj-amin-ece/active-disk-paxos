#pragma once
#include <fmt/format.h>
#include <string>

// Test-only access to the RDMA backend (a friend of rdma::Backend and rdma::ReadChannel). A synthetic completion
// goes the way a real one would, and the raw verbs the tests need are here. It builds the ibv_wc itself so the
// tests do not depend on WorkRequestID's layout. It is the backend's only test hook.
#include "backends/backend.h"
#include "backends/rdma/backend.h"
#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/rc_queue_pair.h"
#include "backends/rdma/read_channel.h"
#include "mem/buffer.h"
#include "mem/buffered_arena.h"
#include "net/packet.h"
#include "net/position.h"
#include "utils/error.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <infiniband/verbs.h>
#include <optional>
#include <poll.h>
#include <utility>

namespace test_support {

struct RdmaAccess {
  using Backend = commpass::backends::rdma::Backend;
  using WorkRequestID = commpass::backends::rdma::WorkRequestID;
  using Position = commpass::net::Position;
  using FrameSink = commpass::backends::FrameSink;
  using Packet = commpass::net::Packet<commpass::mem::ViewBuffer>;
  using BufferType = commpass::mem::BufferedArena::BufferType;

  /** A receive completion of `slot` with `status`, as if from the UC pair to `from`. */
  static void receive_completion(Backend &backend, std::size_t slot, ibv_wc_status status, Position from,
                                 FrameSink &sink) {
    ibv_wc completion{};
    completion.wr_id = WorkRequestID(WorkRequestID::RECEIVE, static_cast<std::uint16_t>(slot));
    completion.status = status;
    completion.qp_num = backend.m_context.qpn_of(from);
    std::size_t delivered = 0;
    backend.dispatch_receive_completion(completion, sink, delivered);
  }

  /** A send completion of SEND `slot` with `status`, as if from the UC pair to `peer`. */
  static void send_completion(Backend &backend, std::size_t slot, ibv_wc_status status, Position peer) {
    ibv_wc completion{};
    completion.wr_id = WorkRequestID(WorkRequestID::SEND, static_cast<std::uint16_t>(slot));
    completion.status = status;
    completion.qp_num = backend.m_context.qpn_of(peer);
    backend.complete_send_wc(completion);
  }

  static bool receive_slot_pending(Backend &backend, std::size_t slot) {
    return backend.m_context.pending_receive_request().test(slot);
  }

  static bool send_slot_free(Backend &backend, std::size_t slot) {
    return backend.m_arena.available<BufferType::SEND>(slot);
  }

  static std::size_t send_free_count(Backend &backend) { return backend.m_arena.free_count<BufferType::SEND>(); }

  static std::size_t send_slot_of(Backend &backend, const Packet &packet) {
    return backend.m_arena.find_buffer(packet).second;
  }

  // The multicast group's repost
  static bool has_group(Backend &backend) { return backend.m_multicast != nullptr; }

  /** The first RECEIVE slot of the group's range: the top `MulticastChannel::receive_slots_of` slots of the area. */
  static std::size_t first_group_slot(Backend &backend) {
    return commpass::backends::rdma::MulticastChannel::first_receive_slot_of(backend.m_arena.geometry());
  }

  static void repost_receive(Backend &backend, std::size_t slot) { backend.repost_receive(slot); }

  static std::uint64_t group_reposts(Backend &backend) { return backend.m_multicast->reposts(); }

  static bool group_membership_held(Backend &backend) {
    return backend.m_multicast != nullptr && backend.m_multicast->membership_held();
  }

  // A frame re-sent from inside its receive slot (the group's GRH left behind)
  static commpass::mem::ViewBuffer receive_buffer(Backend &backend, std::size_t slot) {
    return backend.m_arena.buffer<BufferType::RECEIVE>(slot);
  }

  static bool transmit(Backend &backend, Position destination, Packet &packet) {
    return backend.transmit(destination, packet);
  }

  /** The group's GID as the kernel's membership table spells it: thirty-two hex digits. */
  static std::string group_hex(Backend &backend) {
    std::string out;
    for (const unsigned char byte : backend.m_multicast->group().raw) {
      out += fmt::format("{:02x}", byte);
    }
    return out;
  }

  // The passive region
  static std::pair<std::uint32_t, std::uintptr_t> remote_passive_info(Backend &backend, Position peer,
                                                                      std::size_t slot) {
    return backend.m_context.remote_passive_info(peer, slot);
  }

  /** The peer's receive area: its passive base less the receive and send areas before it (the areas are contiguous and
   * in order). */
  static std::uintptr_t remote_receive_area_address(Backend &backend, Position peer) {
    return backend.m_context.remote_passive_info(peer, 0).second
        - static_cast<std::uintptr_t>((backend.m_arena.receive_slots() + backend.m_arena.send_slots())
                                      * backend.m_arena.stride());
  }

  /** A raw RDMA WRITE of `src` (a SEND slot) over the RC pair to `peer` (UC never reports a remote error to the
   * requester). \return whether the post was accepted */
  static bool raw_rc_write(Backend &backend, Position peer, std::uintptr_t remote_address, std::uint32_t rkey,
                           const commpass::mem::ViewBuffer &source) {
    auto &pair = backend.m_read->m_qps.at(peer.index());
    try {
      pair.post_write(reinterpret_cast<std::uintptr_t>(source.data()), source.size(), backend.m_context.lkey(),
                      remote_address, rkey, WorkRequestID(WorkRequestID::READ, RAW_WRITE_SLOT));
    } catch (const commpass::EnvironmentError &) {
      return false;
    }
    return true;
  }

  /** Poll the send CQ raw until the WRITE above completes (any other completion goes to the backend's own routing);
   * \return its status. */
  static ibv_wc_status await_rc_write_status(Backend &backend, std::chrono::milliseconds budget) {
    const std::uint64_t ours = WorkRequestID(WorkRequestID::READ, RAW_WRITE_SLOT);
    std::optional<ibv_wc_status> status;

    const auto give_up = std::chrono::steady_clock::now() + budget;
    while (!status.has_value() && std::chrono::steady_clock::now() < give_up) {
      backend.m_context.send_cq().poll(
          [&](const ibv_wc &completion) {
            if (completion.wr_id == ours) {
              status = completion.status;
            } else if (const WorkRequestID id(completion.wr_id);
                       id.type() == WorkRequestID::SEND || id.type() == WorkRequestID::RETX) {
              backend.complete_send_wc(completion);
            }
          },
          false);
    }

    return status.value_or(IBV_WC_GENERAL_ERR);
  }

  static constexpr std::uint16_t RAW_WRITE_SLOT = 0xFFF0;

  // The refusal path of a post
  /** Move this node's UC pair to `peer` back to RESET: a post on it is refused by the provider that checks the state
   * (rxe), flushed by one that does not. */
  static bool reset_uc_pair(Backend &backend, Position peer) {
    ibv_qp_attr attributes{};
    attributes.qp_state = IBV_QPS_RESET;
    return ibv_modify_qp(backend.m_context.m_queue_pairs.at(peer.index()).get(), &attributes, IBV_QP_STATE) == 0;
  }

  static std::uint16_t send_fanout_pending(Backend &backend, std::size_t slot) {
    return backend.m_send_fanout.pending(slot);
  }

  // The readiness of the completion channel
  /** Arm the receive queue's completion channel as the loop does before it blocks. */
  static bool arm(Backend &backend) { return backend.arm_readiness(); }

  /** Whether the completion channel holds an event nobody has read (a non-destructive poll of its descriptor). */
  static bool channel_has_event(Backend &backend) {
    pollfd poll_entry{.fd = backend.readiness_fd(), .events = POLLIN, .revents = 0};
    return ::poll(&poll_entry, 1, 0) > 0 && (poll_entry.revents & POLLIN) != 0;
  }

  /** Hold the first `n` RECEIVE slots in the arena (the pool's bookkeeping only: the receive queue keeps them posted).
   */
  static void hold_receive_slots(Backend &backend, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      backend.m_arena.acquire<BufferType::RECEIVE>(i);
    }
  }

  static void release_receive_slots(Backend &backend, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
      backend.m_arena.release<BufferType::RECEIVE>(i);
    }
  }

  static std::size_t receive_free_count(Backend &backend) { return backend.m_arena.free_count<BufferType::RECEIVE>(); }

  /** The atomic word of this node, read from local memory: the probe's word after the probe, a register's word
   * otherwise. */
  static std::uint64_t local_atomic_word(Backend &backend, std::size_t word) {
    return *backend.m_context.atomic_word(word);
  }

  /** `max_rd_atomic` of the read channel's pair to `peer`, as the device holds it (the RC pair's atomic depth). */
  static std::uint32_t max_rd_atomic(Backend &backend, Position peer) {
    ibv_qp_attr attributes{};
    ibv_qp_init_attr init_attributes{};
    if (ibv_query_qp(backend.m_read->m_qps.at(peer.index()).get(), &attributes, IBV_QP_MAX_QP_RD_ATOMIC,
                     &init_attributes)
        != 0) {
      return 0;
    }
    return attributes.max_rd_atomic;
  }
};

}  // namespace test_support
