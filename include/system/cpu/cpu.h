#pragma once

#include "system/cpu/cgroup.h"
#include "system/cpu/isolation.h"
#include "utils/intervals.h"

#include <fstream>
#include <libcgroup.h>
#include <set>
#include <span>
#include <stack>
#include <string>
#include <vector>

/*
 * The CPU model (layer 3, system): the host's cores, the ones the operator isolated at boot, the ones commpass
 * isolates through cgroups. The pinning of a thread to a core set lives here too. `Placement` owns one when an
 * instance asks for isolation; the runtime's `async::this_thread` pins through its static helpers.
 */

namespace commpass::system {

/**
 * The CPU model: the host's cores and their isolation through cgroups. Owned by an instance's system::Placement,
 * which constructs it only when the instance asks for isolation; not a process singleton, whose constructor would
 * mutate the host on first use.
 *
 * Construction creates a `commpass` cgroup without dedicated cores and attaches the process to it. When isolation
 * is requested, the commpass cgroup is assigned the cores to isolate (the set the placement chose or was given).
 * The other cgroups are "isolated away" (their processes moved to the non-isolated cores), so no other process
 * interferes with those cores. Destruction restores the original cgroup configuration: an abrupt end of the
 * program leaves it changed.
 *
 * Not thread-safe: the owning instance's thread drives it.
 */
class CPU {
 private:
  /** The core range the placement hands over: one past the highest online CPU id (`Topology::cores`). */
  std::size_t m_cores;

  /** The cores the instance holds after `isolate`: the commpass cgroup's cpuset. */
  std::set<std::size_t> m_isolated_cores;
  [[maybe_unused]] CGroupInitializer m_cgroup_initializer;  // libcgroup initialised before the cgroups below
  CGroup m_commpass_cgroup;
  std::vector<CGroup> m_isolate_away_cgroups;

 public:
  /** Build an empty CPU set. */
  static cpu_set_t make_empty_cpuset() {
    cpu_set_t cpuset{};
    CPU_ZERO(&cpuset);
    return cpuset;
  }

  /** Build the set of one core. */
  static cpu_set_t make_cpuset(std::size_t core) {
    auto cpuset = make_empty_cpuset();
    CPU_SET(core, &cpuset);
    return cpuset;
  }

  /** Pin the calling thread to `cores`. \throws `EnvironmentError` (`isolation`) when the kernel refuses (a core the
   * host lacks). */
  static void pin_this_thread(const cpu_set_t &cores);

  /** The calling thread's affinity, as a sorted list of cores. \throws `EnvironmentError` (`isolation`) when the kernel
   * refuses to read it. */
  static std::vector<std::size_t> this_thread_cores();

  /** Build the set of `cores`. */
  static cpu_set_t make_cpuset(const std::ranges::range auto &cores) {
    auto cpuset = make_empty_cpuset();
    for (const auto core : cores) {
      CPU_SET(core, &cpuset);
    }
    return cpuset;
  }

  CPU(const CPU &) = delete;
  CPU(CPU &&) = delete;
  CPU &operator=(const CPU &) = delete;
  CPU &operator=(CPU &&) = delete;

  /**
   * The cgroups a level moves off the instance's cores. BALANCED: `user.slice`. HIGH_PERFORMANCE: every sibling of
   * the root with a cpuset, that is `user.slice`, `system.slice`, `init.scope`, and `machine.slice` when present.
   */
  [[nodiscard]] static std::vector<std::string> away_cgroups(IsolationLevel level);

  /**
   * Creates the `commpass` cgroup (no cores yet), attaches the process to it, and opens the away cgroups of the
   * level. `cores` is one past the highest CPU id of the host, as the topology reads it, so a hot-unplugged CPU
   * below it stays in the range of the away list.
   * \throws `EnvironmentError` (`cgroup-write`) when the cgroup cannot be created, attached or opened.
   */
  CPU(IsolationLevel level, std::size_t cores);
  ~CPU() = default;

  /** The core range the model was given: one past the highest online CPU id. */
  [[nodiscard]] std::size_t cores() const noexcept;

  /** Whether `core` is one the instance holds (after `isolate`). */
  [[nodiscard]] bool is_isolated_core(std::size_t core) const noexcept;

  /**
   * Give the instance `cores` (the commpass cgroup's cpuset) and move every cgroup of the away list off `cores` and
   * `kept_free` (the SMT siblings HIGH_PERFORMANCE keeps free). Idempotent for the same sets.
   * \throws `EnvironmentError` (`cgroup-write`) when a write is refused or does not take effect.
   */
  void isolate(std::span<const unsigned> cores, std::span<const unsigned> kept_free);

  /** The `commpass` cgroup (the tests read its effective cpuset). */
  [[nodiscard]] const CGroup &commpass_cgroup() const noexcept { return m_commpass_cgroup; }
};

}  // namespace commpass::system
