#include "backends/rdma/context/base_context.h"

#include "net/header/gr_header.h"
#include "utils/error.h"

#include <cstdint>
#include <utility>

/*
 * The construction of the context (layer 7, backends/rdma): the device opened, the protection domain, the three
 * regions registered with their access, the event channel and the two completion queues. Then the atomic word plane
 * with its capability decided by the device probe, and the two request wrappers the derived contexts' posts go
 * through. The header carries the contract.
 */

namespace commpass::backends::rdma {

int BaseContext::completion_vector_for(ibv_context *context, std::optional<unsigned> completion_vector) {
  if (context == nullptr || !completion_vector.has_value()) {
    return 0;
  }
  if (std::cmp_greater_equal(*completion_vector, context->num_comp_vectors)) {
    Logger::get().warning(
        "RDMA: completion vector {} is beyond the device's {} vector(s): the receive queue takes vector 0",
        *completion_vector, context->num_comp_vectors);
    return 0;
  }
  return static_cast<int>(*completion_vector);
}

BaseContext::BaseContext(const system::Cluster &cluster, const system::NetworkInterface &interface,
                         mem::BufferedArena &arena, std::optional<unsigned> completion_vector)
    : m_cluster(cluster), m_pending_receive_request(arena.receive_slots()), m_send_flags(IBV_SEND_SIGNALED),
      m_interface(interface), m_arena(arena), m_context(open_device(interface.rdma_device_name())),
      m_pd(ibv_alloc_pd(m_context.get()), ibv_dealloc_pd),
      m_mr(ibv_reg_mr(m_pd.get(), m_arena.data(),
                      m_arena.area_bytes(mem::BufferedArena::BufferType::RECEIVE).size()
                          + m_arena.area_bytes(mem::BufferedArena::BufferType::SEND).size(),
                      IBV_ACCESS_LOCAL_WRITE),
           ibv_dereg_mr),
      m_passive_mr(ibv_reg_mr(m_pd.get(), m_arena.area_bytes(mem::BufferedArena::BufferType::LANDING).data(),
                              m_arena.area_bytes(mem::BufferedArena::BufferType::LANDING).size(),
                              IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ),
                   ibv_dereg_mr),
      m_receive_channel(ibv_create_comp_channel(m_context.get()), &ibv_destroy_comp_channel),
      m_receive_cq(CompletionQueue::create(m_context.get(), static_cast<int>(arena.receive_slots()),
                                           m_receive_channel.get(),
                                           completion_vector_for(m_context.get(), completion_vector))),
      m_send_cq(CompletionQueue::create(m_context.get(), static_cast<int>(arena.send_slots()))) {
  if (!m_context) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to open device");
  }
  if (!m_pd) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to allocate protection domain");
  }
  if (!m_mr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to register memory region");
  }
  if (!m_passive_mr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to register the passive memory region");
  }
  if (!m_receive_channel) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create completion event channel");
  }

  // The one-sided atomic plane lives in its own region, an array of 64-bit words. RDMA atomics require a target
  // address aligned to eight bytes, which the array's storage is. `make_unique<T[]>` value-initializes, so every word
  // starts at 0.
  const std::size_t atomic_total = ATOMIC_DATA_WORDS + ATOMIC_SCRATCH_WORDS;
  m_atomic_region = std::make_unique<std::uint64_t[]>(atomic_total);
  const int atomic_access =
      IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_ATOMIC;
  m_atomic_mr.reset(ibv_reg_mr(m_pd.get(), m_atomic_region.get(), atomic_total * sizeof(std::uint64_t), atomic_access));

  // Whether the region carries IBV_ACCESS_REMOTE_ATOMIC. A region registered by the fallback is read and write only,
  // so it never advertises atomics, whatever the device probe below says.
  const bool flagged_mr_ok = m_atomic_mr != nullptr;
  if (!flagged_mr_ok) {
    // A missing atomic capability does not show at registration, so something else went wrong here: an access
    // combination the provider rejects, say. The retry without the atomic flag lets the backend still construct; only
    // a second failure is fatal.
    m_atomic_mr.reset(ibv_reg_mr(m_pd.get(), m_atomic_region.get(), atomic_total * sizeof(std::uint64_t),
                                 IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ));
    if (!m_atomic_mr) {
      throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to register the atomic word region");
    }
  }

  // The device probe, not the registration, decides whether atomics work: the registration succeeds on a device
  // without them (\see atomic_capable). The probe's answer gates every use and is what the read channel advertises.
  m_atomic_capable = flagged_mr_ok && m_interface.is_rdma_atomic_supported();
}

void BaseContext::create_receive_request(std::size_t slot) {
  if (m_pending_receive_request.test(slot)) {
    return;
  }

  post_receive(m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(slot),
               WorkRequestID(WorkRequestID::RECEIVE, static_cast<std::uint16_t>(slot)));

  m_pending_receive_request.set(slot);
}

bool BaseContext::create_send_request(net::Position peer, const mem::ViewBuffer &buffer) {
  const auto &[area, slot] = m_arena.find_buffer(buffer);
  // A buffer of the receive area is a received packet re-sent: its completion gives the slot back to the receive path.
  const WorkRequestID::Type type =
      area == mem::BufferedArena::BufferType::RECEIVE ? WorkRequestID::RETX : WorkRequestID::SEND;
  return create_send_request(peer, buffer, WorkRequestID(type, static_cast<std::uint16_t>(slot)));
}

bool BaseContext::create_send_request(net::Position peer, const mem::ViewBuffer &buffer, WorkRequestID id) {
  assert(m_arena.is_valid(buffer));
  return post_send(peer, buffer, id);
}
}  // namespace commpass::backends::rdma
