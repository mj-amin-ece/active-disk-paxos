#pragma once

/*
 * The isolation options (layer 3, system): what is moved off the instance's cores, and whether the cores the
 * operator isolated at boot are chosen. Two fields of the system configuration; `Placement` acts on them.
 */

namespace commpass::system {

/**
 * The isolation level (`SystemConfiguration::isolation_level`): the paper's option. The instance has one thread,
 * the loop's, pinned to the first of its cores: the configuration's explicit set, or one core chosen by topology.
 * The levels differ in what is moved off those cores.
 */
enum class IsolationLevel {
  /**
   * No isolation: the cores untouched, the loop's thread running wherever the kernel schedules it.
   */
  NONE,
  /**
   * The instance's cores go to the commpass cgroup and `user.slice` is moved off them.
   */
  BALANCED,
  /**
   * As BALANCED, and every sibling cgroup of the root with a cpuset is moved off the cores and the SMT siblings the
   * automatic choice keeps free. Those cgroups are `user.slice`, `system.slice`, `init.scope`, and `machine.slice`
   * when present. The interrupts of the data NIC are moved off them too, except the configured queue's, placed by
   * the loop's wait. A host keeps three cores for the rest: with fewer than four the placement throws
   * `EnvironmentError` (`too-few-cores`).
   */
  HIGH_PERFORMANCE,
};

static constexpr IsolationLevel DEFAULT_ISOLATION_LEVEL = IsolationLevel::NONE;

/**
 * The policy for the cores the operator reserved at boot with `isolcpus=`, listed in /sys/devices/system/cpu/isolated
 * (the boot shield play sets it).
 *
 * IGNORE  (default): those cores are the operator's for another workload. The automatic choice never takes one,
 *          and an explicit set naming one throws `ConfigError` (`isolation`).
 * PREFER : the automatic choice takes a boot-isolated core first, one on the data NIC's node before the others:
 *          the strongest shield the kernel offers for the loop's thread. It falls back to the choice by topology
 *          when the boot line has none, so the same binary runs unchanged on an untuned machine. An explicit set
 *          may name one.
 * REQUIRE: like PREFER, but the automatic choice throws `EnvironmentError` (`isolation`) at run() when no
 *          boot-isolated core exists. For benchmarks and dedicated deployments, where a silent fallback to
 *          unshielded cores would invalidate the results.
 */
enum class KernelIsolatedCores {
  IGNORE,
  PREFER,
  REQUIRE,
};

}  // namespace commpass::system
