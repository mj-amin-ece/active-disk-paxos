#pragma once

#include <cstdint>
#include <infiniband/verbs.h>

/*
 * What the three queue pair classes share (layer 7, backends/rdma). The deleter destroys a driver's `ibv_qp` with a
 * failure logged. The Q_Key is what every UD datagram of this library carries, and the packet sequence number is
 * what the pairs start at. `rc_queue_pair.h`, `uc_queue_pair.h` and `ud_queue_pair.h` are the pairs themselves,
 * each an owning movable class.
 */

namespace commpass::backends::rdma {

/**
 * The Q_Key of this library's UD queue pairs: a datagram whose Q_Key differs from the receiver's is dropped by the
 * device. So every commpass UD pair uses this one value and reaches every other. Arbitrary; the high bit is left
 * clear, as the specification reserves Q_Keys with it set for privileged senders.
 */
inline constexpr std::uint32_t QKEY = 0x11111111;

/** The packet sequence number a pair's send and receive queues start at: 0, as both ends agree without exchanging one.
 */
inline constexpr std::uint32_t DEFAULT_PSN = 0;

/** The deleter of a driver-created queue pair: `ibv_destroy_qp`; a failed destroy is logged at WARNING, never thrown.
 */
struct QueuePairDeleter {
  /** Destroy `pair` (null: nothing); a failure is logged. */
  void operator()(ibv_qp *pair) const noexcept;
};

}  // namespace commpass::backends::rdma
