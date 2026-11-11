#pragma once

#include "utils/error.h"

#include <algorithm>
#include <infiniband/verbs.h>
#include <limits>
#include <memory>

/*
 * The completion queue (layer 7, backends/rdma): an owning wrapper of the driver's `ibv_cq`. It is created on a
 * device, optionally bound to a completion channel the loop can block on, and polled in batches into a callback.
 * When it goes out of scope it is destroyed, a failure logged, never thrown. The contexts hold one for receives and
 * one for sends; the queue pairs are created on them. An ordinary movable class.
 */

namespace commpass::backends::rdma {

/**
 * A completion queue of the device, owned: `create` makes one, the destructor destroys it. Movable, never copied
 * (one owner per driver handle). An empty queue (`get() == nullptr`) is what a default-constructed or moved-from
 * object holds.
 */
class CompletionQueue {
 public:
  /** The deleter: `ibv_destroy_cq`; a failed destroy (EBUSY: an event never acknowledged, a queue pair still attached)
   * is logged at WARNING, never silent. */
  struct Deleter {
    /** Destroy `queue` (null: nothing); a failure is logged. */
    void operator()(ibv_cq *queue) const noexcept;
  };

  /** Completions dequeued per `ibv_poll_cq` by `poll`: one call reaps a batch of posts (\see
   * Backend::DRAIN_EVERY_POSTS). */
  static constexpr int POLL_BATCH = 32;

  CompletionQueue() noexcept = default;

  /** Take ownership of a queue the driver created. */
  explicit CompletionQueue(ibv_cq *owned) noexcept : m_cq(owned) {}

  /**
   * Create a queue of `entries` completions on `context`, bound to `channel` when one is given (the queue's events
   * are then readable on the channel's descriptor: `channel_fd`).
   * \param completion_vector the completion vector (the device's interrupt; `SystemConfiguration::queues`), 0 by
   *        default
   * \throws `EnvironmentError` (`verbs-setup`) when the device refuses the queue.
   */
  [[nodiscard]] static CompletionQueue create(ibv_context *context, int entries, ibv_comp_channel *channel = nullptr,
                                              int completion_vector = 0);

  /** The driver's queue, for the verbs that take it (`ibv_create_qp`, `ibv_poll_cq`, `ibv_req_notify_cq`); null when
   * empty. */
  [[nodiscard]] ibv_cq *get() noexcept { return m_cq.get(); }

  /** The driver's queue, read-only. */
  [[nodiscard]] const ibv_cq *get() const noexcept { return m_cq.get(); }

  /** The completion event channel the queue was created with, or null when it has none (or is empty). */
  [[nodiscard]] ibv_comp_channel *channel() const noexcept { return m_cq ? m_cq->channel : nullptr; }

  /** The channel's file descriptor, or -1 when the queue has no channel: what the loop blocks on (\see
   * Backend::readiness_fd). */
  [[nodiscard]] int channel_fd() const noexcept { return channel() != nullptr ? channel()->fd : -1; }

  /**
   * Poll the queue and call `function` on every completion dequeued, in batches of `POLL_BATCH`.
   * \param function the function to call for each completion
   * \param blocking whether to spin until at least one completion is available
   * \param limit the most completions to dequeue (-1: no limit)
   * \throws `EnvironmentError` (`verbs-poll`) when the poll itself fails.
   */
  template<typename Function>
  void poll(Function &&function, bool blocking = true, int limit = -1) {
    // A template on the callable: the drain's lambda inlines where a std::function would be built and called per
    // drain, on the one-sided path's every spin.
    if (limit < 0) {
      limit = std::numeric_limits<int>::max();
    }
    int dequeued = 0;
    const int batch_size = std::min(limit, POLL_BATCH);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays,modernize-avoid-c-arrays): the verbs' array
    struct ibv_wc completions[POLL_BATCH];

    // The first batch: spin for it when blocking, else return on an empty queue.
    do {
      dequeued = ibv_poll_cq(m_cq.get(), batch_size, completions);
      if (dequeued < 0) {
        throw EnvironmentError(ErrorCode::VERBS_POLL, "Failed to poll completion queue");
      }
      if (!blocking && dequeued == 0) {
        return;
      }
    } while (dequeued == 0);

    // Every batch dequeued goes to the callback, up to the limit or an empty queue.
    do {
      for (int i = 0; i < dequeued; ++i) {
        function(completions[i]);
        --limit;
      }
      dequeued = ibv_poll_cq(m_cq.get(), batch_size, completions);
    } while (limit > 0 && dequeued > 0);
  }

 private:
  std::unique_ptr<ibv_cq, Deleter> m_cq;
};

}  // namespace commpass::backends::rdma
