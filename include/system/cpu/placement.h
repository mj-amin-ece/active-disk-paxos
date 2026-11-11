#pragma once

#include "system/configuration.h"
#include "system/cpu/cpu.h"
#include "system/cpu/isolation.h"
#include "system/cpu/topology.h"

#include <atomic>
#include <cstddef>
#include <optional>
#include <pthread.h>
#include <vector>

/*
 * Where an instance's loop runs (layer 3, system): the isolation options turned into a core the loop's thread is
 * pinned to, through the CPU model. The process-wide hold keeps two instances from fighting over the cgroup. The
 * facade constructs one per instance and calls `apply` in `run`'s prologue.
 */

namespace commpass::system {

/**
 * Where an instance's loop runs: the CPU model as a member of the instance instead of a process singleton. With
 * `IsolationLevel::NONE` it touches nothing. Otherwise the constructor takes the one isolation hold of the process;
 * another instance holding it is refused with `ConfigError` (`isolation-in-use`). One cgroup per process is the
 * kernel's model. The constructor then creates and attaches the `commpass` cgroup, and keeps the topology with the
 * operator's boot-isolated cores. `apply()` (the `run()` prologue) adopts those when asked, isolates the cores (the
 * configuration's explicit set, or the choice by topology) and pins the calling thread to the first. The destructor
 * restores the thread's affinity and the cgroups it changed, and releases the hold.
 *
 * Not copyable, not movable: the instance owns it behind its one pointer.
 */
class Placement {
 private:
  SystemConfiguration m_configuration;
  Topology m_topology;

  /** The CPU model, constructed (the cgroup created and attached) when the level is not NONE. */
  std::optional<CPU> m_cpu;
  bool m_holds{false};

  /** The instance's cores after `apply()`: the configuration's, or those the choice made. */
  std::vector<unsigned> m_cores;

  /** The SMT siblings kept free of every other cgroup (HIGH_PERFORMANCE's automatic choice). */
  std::vector<unsigned> m_kept_free;

  /** The constructing thread's affinity before any cgroup was touched, restored at destruction on that thread. */
  std::optional<std::vector<std::size_t>> m_affinity_before;
  pthread_t m_pinned_thread{};
  static std::atomic<bool> s_isolation_held;

 public:
  /**
   * Takes the one isolation hold of the process, then creates the `commpass` cgroup and attaches the process to it.
   * With `IsolationLevel::NONE` it touches nothing.
   * \param configuration the configuration in force (the `run()` prologue's)
   * \param topology the host as `Topology::read` tells it (or a made-up one, in a test)
   * \throws `EnvironmentError` (`too-few-cores`) when the level is HIGH_PERFORMANCE on a host with fewer than four
   *         cores (before anything is held).
   * \throws `ConfigError` (`isolation`) when an explicit `cores` names a core the host lacks or a boot-isolated one
   *         under IGNORE (checked before any cgroup is touched).
   * \throws `ConfigError` (`isolation-in-use`) when the level is not NONE and another Placement holds the isolation.
   * \throws `EnvironmentError` (`cgroup-write`) when the cgroup cannot be created or attached (no root, no cgroup v2).
   */
  Placement(const SystemConfiguration &configuration, const Topology &topology);
  Placement(const Placement &) = delete;
  Placement &operator=(const Placement &) = delete;
  Placement(Placement &&) = delete;
  Placement &operator=(Placement &&) = delete;

  /** Restores the affinity of the thread `apply()` pinned, the cgroups (through the CPU model's destructor), and
   * releases the hold of the process. */
  ~Placement();

  /**
   * Applies the placement in the `run()` prologue: a no-op with NONE. Otherwise the cores are the configuration's, or
   * the choice by topology (`choose_cores`), logged at INFO with its rule. They are given to the commpass cgroup with
   * the away cgroups moved off them, and the calling thread is pinned to the first core (its affinity was saved at
   * construction). Idempotent: a second call re-pins to the same core.
   * \throws `EnvironmentError` (`isolation`) when no core qualifies, REQUIRE finds no boot-isolated core, or the
   *         affinity call is refused.
   * \throws `EnvironmentError` (`cgroup-write`) when a cgroup write is refused.
   */
  void apply();

  [[nodiscard]] IsolationLevel level() const noexcept { return m_configuration.isolation_level; }

  /** Whether this placement holds the process's isolation (a level other than NONE). */
  [[nodiscard]] bool holds() const noexcept { return m_holds; }

  /** Whether any Placement of this process holds the isolation. */
  [[nodiscard]] static bool isolation_held() noexcept { return s_isolation_held.load(std::memory_order_acquire); }

  /** The cores this placement dedicated to the instance: 0 before `apply()` or with NONE, the set's size after. */
  [[nodiscard]] std::size_t dedicated_cores() const noexcept { return m_cores.size(); }

  /** The loop's core after `apply()`: the set's first. \throws `LogicError` (`bad-argument`) when called before it, or
   * with NONE. */
  [[nodiscard]] std::size_t dedicated_core() const;

  /** The instance's cores after `apply()` (empty before, or with NONE). */
  [[nodiscard]] const std::vector<unsigned> &cores() const noexcept { return m_cores; }

  /** The SMT siblings kept free of every other cgroup after `apply()` (HIGH_PERFORMANCE's automatic choice; empty
   * otherwise). */
  [[nodiscard]] const std::vector<unsigned> &kept_free() const noexcept { return m_kept_free; }

  /** The host as the placement was given it. */
  [[nodiscard]] const Topology &topology() const noexcept { return m_topology; }

  /** HIGH_PERFORMANCE needs this many cores: three stay for every other cgroup. */
  static constexpr unsigned MIN_CORES_HIGH_PERFORMANCE = 4;

  /** The CPU model, for the tests and the examples; nullopt with NONE. */
  [[nodiscard]] const std::optional<CPU> &cpu() const noexcept { return m_cpu; }
};

}  // namespace commpass::system
