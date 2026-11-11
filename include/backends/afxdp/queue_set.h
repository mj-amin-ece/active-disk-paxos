#pragma once

#include "utils/error.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <span>
#include <string>
#include <vector>

/*
 * AF_XDP's queue set (layer 7, backends): the RX queues the backend binds one socket each to. It is resolved from
 * the program's request (`SystemConfiguration::queues`) against what the NIC does. A NIC that steers sends this
 * process's port to one queue with an ntuple rule; one that does not spreads the flows by RSS over every queue. The
 * set travels in the record's blob, so the two-instance rule is decided from the records on every node (one process
 * per queue set).
 */

namespace commpass::backends::afxdp {

/** "{0}", "{0,1,2,3}": a list of queues as the logs and the refusals spell it. */
[[nodiscard]] inline std::string queue_list(std::span<const unsigned> queues) {
  std::string out = "{";
  for (std::size_t i = 0; i < queues.size(); ++i) {
    out += (i == 0 ? "" : ",") + std::to_string(queues[i]);
  }
  return out + "}";
}

/** The queues an AF_XDP instance binds: a bit per queue (queues 0 to 63) and whether the NIC steers the port to the
 * set's one queue. */
struct QueueSet {
  /** Bit `q` set: queue `q` is in the set. */
  std::uint64_t mask{0};

  /** The NIC steers this process's port to the set's one queue (an ntuple rule): what the two-instance rule needs. */
  bool steered{false};

  /** The queues in the set, in order. */
  [[nodiscard]] std::vector<unsigned> queues() const {
    std::vector<unsigned> out;
    for (unsigned queue = 0; queue < MAX_QUEUES; ++queue) {
      if ((mask & (std::uint64_t{1} << queue)) != 0) {
        out.push_back(queue);
      }
    }
    return out;
  }

  /** How many queues the set has. */
  [[nodiscard]] std::size_t size() const noexcept { return static_cast<std::size_t>(std::popcount(mask)); }

  /** No queue in both sets. */
  [[nodiscard]] bool disjoint(const QueueSet &other) const noexcept { return (mask & other.mask) == 0; }

  /** The set as the logs and the refusals spell it (\see queue_list). */
  [[nodiscard]] std::string to_string() const { return queue_list(queues()); }

  /** The queues a set can name: the mask's bits. */
  static constexpr unsigned MAX_QUEUES = 64;
  bool operator==(const QueueSet &) const = default;
};

/**
 * The resolved set of `request` on a NIC that `steerable` (takes ntuple rules) and has `rx_queues` RX queues.
 * - Empty and steerable: queue 0 steered (the port's rule sends every flow there).
 * - Empty and not steerable: every queue (RSS spreads the flows, so a socket on each sees them all; one queue is {0}).
 * - One queue and steerable: that queue steered.
 * - Several queues and steerable: refused (one flow goes to one queue; the rule cannot split it).
 * - Not steerable and the request is every queue: that set.
 * - Not steerable and a proper subset: refused (a subset misses the flows RSS places elsewhere).
 * - A queue the NIC lacks, or past the mask's 64: refused.
 * - More RX queues than the mask names, without steering: refused (no silent subset).
 * \throws `ConfigError` (`queues`) when the request is refused; the message names the request, the NIC's facts and
 *         the reason.
 */
[[nodiscard]] inline QueueSet resolve_queue_set(std::span<const unsigned> request, bool steerable, unsigned rx_queues) {
  // What no set can name: a queue the NIC lacks or the mask cannot hold, and more unsteered queues than the mask has
  // bits.
  const unsigned queues_on_nic = rx_queues == 0 ? 1 : rx_queues;
  for (const unsigned queue : request) {
    if (queue >= queues_on_nic || queue >= QueueSet::MAX_QUEUES) {
      throw ConfigError(ErrorCode::QUEUES,
                        fmt::format("queue {} is not on the NIC ({} RX queue(s); a set names queues below {})", queue,
                                    queues_on_nic, QueueSet::MAX_QUEUES));
    }
  }
  if (!steerable && queues_on_nic > QueueSet::MAX_QUEUES) {
    throw ConfigError(
        ErrorCode::QUEUES,
        fmt::format(
            "{} RX queues and no flow steering: a set names at most {} queues, and sockets on {} of them would miss the flows RSS places on the rest; reduce the channels (ethtool -L) or steer",
            queues_on_nic, QueueSet::MAX_QUEUES, QueueSet::MAX_QUEUES));
  }

  // An empty request: queue 0 steered, or every queue without steering.
  QueueSet set;
  if (request.empty()) {
    if (steerable) {
      set.mask = 1;
      set.steered = true;
      return set;
    }
    const unsigned every = queues_on_nic >= QueueSet::MAX_QUEUES ? QueueSet::MAX_QUEUES : queues_on_nic;
    // Every queue: all ones when the count is the mask's width (a shift by 64 is undefined), else the low bits.
    set.mask = every == QueueSet::MAX_QUEUES ? ~std::uint64_t{0} : (std::uint64_t{1} << every) - 1;
    return set;
  }

  // A request that names queues: one queue with steering, every queue without.
  for (const unsigned queue : request) {
    set.mask |= std::uint64_t{1} << queue;
  }
  if (steerable) {
    if (set.size() != 1) {
      throw ConfigError(
          ErrorCode::QUEUES,
          fmt::format(
              "queues {} on a NIC that steers: one flow goes to one queue, so the port's rule can send it to one of them only; name one queue, or none for queue 0",
              queue_list(request)));
    }
    set.steered = true;
    return set;
  }

  const std::uint64_t every =
      queues_on_nic >= QueueSet::MAX_QUEUES ? ~std::uint64_t{0} : (std::uint64_t{1} << queues_on_nic) - 1;  // as above
  if (set.mask != every) {
    throw ConfigError(
        ErrorCode::QUEUES,
        fmt::format(
            "queues {} on a NIC with {} RX queues and no flow steering: a subset misses flows (RSS places them on every queue); name every queue, or none for all of them",
            queue_list(request), queues_on_nic));
  }
  return set;
}

}  // namespace commpass::backends::afxdp
