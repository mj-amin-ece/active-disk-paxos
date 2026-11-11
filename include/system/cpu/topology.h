#pragma once

#include "system/cpu/isolation.h"

#include <filesystem>
#include <span>
#include <string>
#include <vector>

/*
 * The host's CPU topology and the choice of cores (layer 3, system). `Topology::read` is sysfs as the kernel writes
 * it, its root injectable so a unit test reads a made-up host. `choose_cores` and `check_cores` are pure functions
 * over it that the placement calls. The automatic choice skips core 0, prefers the data NIC's NUMA node and the
 * boot-isolated cores under PREFER/REQUIRE, and takes one core. Under HIGH_PERFORMANCE it names the core's SMT
 * siblings to keep every other cgroup off. An explicit set is checked against the host.
 */

namespace commpass::system {

/** The host as sysfs tells it. */
struct Topology {
  /** One past the highest online CPU id (`/sys/devices/system/cpu/online`): the size of the per-CPU vectors and the
   * cgroups' range. */
  unsigned cores{0};

  /** The online CPUs themselves, ascending: a gap is a hot-unplugged CPU, neither chosen nor accepted. */
  std::vector<unsigned> online;

  /** Per CPU, its SMT siblings, itself included (`cpuN/topology/thread_siblings_list`). */
  std::vector<std::vector<unsigned>> siblings;

  /** Per CPU, its NUMA node (`/sys/devices/system/node/nodeK/cpulist`); -1 when the host lists none. */
  std::vector<int> numa_node;

  /** The data NIC's node (`/sys/class/net/<if>/device/numa_node`); -1 when absent or unknown (a virtual NIC). */
  int nic_node{-1};

  /** The boot-isolated CPUs (`/sys/devices/system/cpu/isolated`: `isolcpus=`), in order. */
  std::vector<unsigned> boot_isolated;

  /**
   * Read `root` (the host's `/sys`, or a made-up tree) for the CPUs and, when `interface` is given, the NIC's node.
   * \throws `EnvironmentError` (`isolation`) when the CPUs cannot be read.
   */
  [[nodiscard]] static Topology read(const std::filesystem::path &root = "/sys", const std::string &interface = "");
};

/** The automatic choice: the cores, the siblings kept free of every other cgroup (HIGH_PERFORMANCE), and the rule that
 * chose them. */
struct CoreChoice {
  std::vector<unsigned> cores;
  std::vector<unsigned> excluded_siblings;
  std::string reason;
};

/**
 * The automatic choice: core 0 and the offline CPUs skipped; the boot-isolated cores first under PREFER and
 * REQUIRE, those on the data NIC's node before the others. REQUIRE without any throws. Then the data NIC's node is
 * preferred. One core is taken, with its SMT siblings excluded under HIGH_PERFORMANCE.
 * \throws `EnvironmentError` (`isolation`) when no core qualifies, or REQUIRE finds no boot-isolated core.
 */
[[nodiscard]] CoreChoice choose_cores(const Topology &topology, IsolationLevel level, KernelIsolatedCores kernel_cores);

/**
 * Check an explicit set against the host before any cgroup is touched: not empty, no core twice, every core online,
 * none boot-isolated under IGNORE. The operator reserved those for another workload.
 * \throws `ConfigError` (`isolation`) when a check fails, naming the core.
 */
void check_cores(const Topology &topology, std::span<const unsigned> cores, KernelIsolatedCores kernel_cores);

}  // namespace commpass::system
