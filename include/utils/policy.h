#pragma once

#include "utils/error.h"

#include <chrono>

/*
 * The wait policies (layer 1, utils): how a timer, and the loop that runs it, waits for its next deadline (spinning,
 * sleeping, or a mix). The rule that picks one from an interval is here too. In the lowest layer so a backend can name
 * its idle policy (`Backend::idle_policy`); the waits themselves live with the loop (`runtime/`).
 */

namespace commpass::async {

/**
 * How the loop waits while nothing is due. A backend names one as its idle policy, every timer carries one, and
 * `SystemConfiguration::power_level` is one. The loop waits by the most demanding of them: the more a policy spins,
 * the sooner an event is served and the more power the core draws.
 */
enum class Policy {
  /** The loop spins: it polls the backend without blocking until a frame arrives or the next deadline passes. */
  HIGH_THROUGHPUT,

  /** The loop polls for a grace after a backend's event before it blocks, and blocks for three quarters of a timer's
   * wait before it spins to the deadline. */
  BALANCED,

  /** The loop blocks on its descriptors until an event or the next deadline. */
  LOW_POWER,

  /** No wait of its own: a timer's is resolved from its interval (\see resolve), and a power level of AUTO leaves each
   * backend its idle policy. */
  AUTO
};

/** Below this interval only a spinning wait keeps the relative error small: `HIGH_THROUGHPUT`. */
inline constexpr std::chrono::nanoseconds SPIN_BELOW = std::chrono::microseconds(100);

/** Below this interval a sleep's wake-up latency is still a visible fraction of it: `BALANCED`; above, `LOW_POWER`. */
inline constexpr std::chrono::nanoseconds BALANCE_BELOW = std::chrono::milliseconds(10);

/** The policy for a timer of `interval`: the one that draws the least power while the wait's relative error stays
 * small. */
[[nodiscard]] inline Policy choose_policy(std::chrono::nanoseconds interval) {
  if (interval < SPIN_BELOW) {
    return Policy::HIGH_THROUGHPUT;
  }
  if (interval < BALANCE_BELOW) {
    return Policy::BALANCED;
  }
  return Policy::LOW_POWER;
}

/**
 * `policy`, with AUTO resolved for `interval` (\see choose_policy).
 * \throws `ConfigError` (`invalid-option`) when `policy` holds a value that is no policy.
 */
[[nodiscard]] inline Policy resolve(Policy policy, std::chrono::nanoseconds interval) {
  if (policy == Policy::AUTO) {
    policy = choose_policy(interval);
  }
  switch (policy) {
    case Policy::HIGH_THROUGHPUT:
    case Policy::BALANCED:
    case Policy::LOW_POWER: return policy;
    default: throw ConfigError(ErrorCode::INVALID_OPTION, "Invalid policy");
  }
}

}  // namespace commpass::async
