#include "backends/rdma/completion_queue.h"

#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <cstring>
#include <limits>

/*
 * The completion queue's verbs (layer 7, backends/rdma): the creation on the device, the batched poll, the destroy
 * with its warning. The header carries the contract.
 */

namespace commpass::backends::rdma {

void CompletionQueue::Deleter::operator()(ibv_cq *queue) const noexcept {
  if (queue == nullptr) {
    return;
  }
  if (const int rc = ibv_destroy_cq(queue); rc != 0) {
    Logger::get().warning("RDMA: ibv_destroy_cq failed: {} (the queue and its channel leak)", std::strerror(rc));
  }
}

CompletionQueue CompletionQueue::create(ibv_context *context, int entries, ibv_comp_channel *channel,
                                        int completion_vector) {
  ibv_cq *const queue = ibv_create_cq(context, entries, nullptr, channel, completion_vector);
  if (queue == nullptr) {
    throw EnvironmentError(ErrorCode::VERBS_SETUP, "Failed to create completion queue");
  }
  return CompletionQueue(queue);
}

}  // namespace commpass::backends::rdma
