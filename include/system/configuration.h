#pragma once

#include "system/cpu/isolation.h"
#include "utils/policy.h"

#include <vector>

/*
 * The paper's `config_options(isolation_level, power_level, queues, cores)` as one struct (layer 3, system). Held
 * by `Options::system` for `init`, where `queues` is read and fixed, and set again by `Commpass::config_options()`
 * between `init` and `run()`. The `run()` prologue applies it: the placement is constructed from the configuration
 * in force, the loop takes the power level as its wait floor.
 */

namespace commpass::system {

/** The system configuration: the four knobs of the paper's Table 1 row, each with the meaning its page gives it. */
struct SystemConfiguration {
  /** Whether the instance claims cores and `run()` pins its thread: `NONE`, `BALANCED`, `HIGH_PERFORMANCE` (the frozen
   * levels). */
  IsolationLevel isolation_level{IsolationLevel::NONE};

  /** Whether boot-isolated cores (`isolcpus=`) are adopted into the choice: `IGNORE`, `PREFER`, `REQUIRE`. */
  KernelIsolatedCores kernel_isolated_cores{KernelIsolatedCores::IGNORE};

  /**
   * The loop's wait floor for every backend. `AUTO` leaves each backend its own wait (RDMA spins, UDP polls for the
   * grace then blocks, AF_XDP blocks). `HIGH_THROUGHPUT`, `BALANCED` and `LOW_POWER` floor it, and `HIGH_THROUGHPUT`
   * also holds the power state of the cores for the life of the instance.
   */
  async::Policy power_level{async::Policy::AUTO};

  /** The cores of the instance: the loop's thread is pinned to the first, the commpass cgroup's cpuset is the set;
   * empty: chosen by topology. */
  std::vector<unsigned> cores{};  // NOLINT(readability-redundant-member-init): a designated initializer may omit it
                                  // (-Wmissing-field-initializers otherwise)
  /**
   * The NIC RX queues this process asks for; empty: the backend's default (queue 0). The UDP backend steers its port
   * to the first; the AF_XDP backend binds a socket on each. Fixed at `init`: `config_options` refuses another list.
   */
  std::vector<unsigned> queues{};  // NOLINT(readability-redundant-member-init): as cores

  bool operator==(const SystemConfiguration &) const = default;
};

}  // namespace commpass::system
