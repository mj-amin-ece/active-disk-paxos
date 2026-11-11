#pragma once

#include <chrono>

/*
 * The two time types of the timers (layer 8, runtime). A duration in nanoseconds, which every `std::chrono` unit
 * converts to. A point on the steady clock, which deadlines are made of. The point that stands for "never" is named
 * here too.
 */

namespace commpass::async {

/** A duration: `std::chrono::nanoseconds`, so that an interval written in any unit converts without a cast. */
using Duration = std::chrono::nanoseconds;

/** A point on the steady clock: what deadlines are made of (NTP slews the system clock). */
using SteadyTime = std::chrono::steady_clock::time_point;

/**
 * The point that stands for "never": the clock's epoch, which a default-constructed `SteadyTime` holds. A timestamp
 * keeps it until its event happens. A reading of the steady clock is later, so the two never compare equal.
 */
inline constexpr SteadyTime NEVER{};

}  // namespace commpass::async
