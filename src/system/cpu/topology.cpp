#include "system/cpu/topology.h"

#include "utils/error.h"
#include "utils/intervals.h"

#include <algorithm>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <optional>
#include <string>

/*
 * The topology's sources (layer 3, system): the sysfs files read into the struct. The two pure functions over it
 * follow: the automatic choice and the check of an explicit set.
 */

namespace commpass::system {

namespace {
/** The file's first line, or nothing when it cannot be read. */
std::optional<std::string> first_line(const std::filesystem::path &path) {
  std::ifstream input(path);
  std::string line;
  if (!input.is_open() || !std::getline(input, line)) {
    return std::nullopt;
  }
  return line;
}

/** A file holding one non-negative number, or nothing when absent, blank or malformed (a guard against an untyped
 * exception out of `run()`). */
std::optional<int> number_in(const std::filesystem::path &path) {
  const auto line = first_line(path);
  if (!line.has_value() || line->empty() || !std::ranges::all_of(*line, [](char letter) {
        return std::isdigit(static_cast<unsigned char>(letter)) != 0;
      })) {
    return std::nullopt;
  }
  return std::stoi(*line);
}

/** A CPU list file ("0-3,8-11") as the CPUs it names, empty when absent or blank. */
std::vector<unsigned> cpu_list(const std::filesystem::path &path) {
  const auto line = first_line(path);
  if (!line.has_value() || line->empty()) {
    return {};
  }
  std::vector<unsigned> cpus;
  for (const int cpu : utils::string_to_interval(*line)) {
    cpus.push_back(static_cast<unsigned>(cpu));
  }
  return cpus;
}
}  // namespace

Topology Topology::read(const std::filesystem::path &root, const std::string &interface) {
  Topology topology;
  const auto cpu_dir = root / "devices" / "system" / "cpu";
  const std::vector<unsigned> online = cpu_list(cpu_dir / "online");
  if (online.empty()) {
    throw EnvironmentError(ErrorCode::ISOLATION,
                           fmt::format("the host's CPUs cannot be read ({})", (cpu_dir / "online").string()));
  }
  topology.cores = *std::ranges::max_element(online) + 1;
  topology.online = online;
  std::ranges::sort(topology.online);

  // The per-CPU vectors, sized by the highest online CPU id: the SMT siblings first.
  topology.siblings.resize(topology.cores);
  topology.numa_node.assign(topology.cores, -1);
  for (unsigned cpu = 0; cpu < topology.cores; ++cpu) {
    topology.siblings[cpu] = cpu_list(cpu_dir / fmt::format("cpu{}", cpu) / "topology" / "thread_siblings_list");
    if (topology.siblings[cpu].empty()) {
      topology.siblings[cpu] = {cpu};  // no SMT information: a core of its own
    }
  }

  // The NUMA node of each CPU, from the `cpulist` of every `nodeK` directory.
  const auto node_dir = root / "devices" / "system" / "node";
  if (std::filesystem::is_directory(node_dir)) {
    const std::string prefix = "node";
    for (const auto &entry : std::filesystem::directory_iterator(node_dir)) {
      const std::string name = entry.path().filename().string();
      if (!name.starts_with(prefix) || name.size() <= prefix.size()
          || !std::ranges::all_of(name.substr(prefix.size()),
                                  [](char letter) { return std::isdigit(static_cast<unsigned char>(letter)) != 0; })) {
        continue;
      }
      const int node = std::stoi(name.substr(prefix.size()));  // digits only, checked above
      for (const unsigned cpu : cpu_list(entry.path() / "cpulist")) {
        if (cpu < topology.cores) {
          topology.numa_node[cpu] = node;
        }
      }
    }
  }

  if (!interface.empty()) {
    // "-1" on a device without a node reads as malformed: no node either way.
    topology.nic_node = number_in(root / "class" / "net" / interface / "device" / "numa_node").value_or(-1);
  }
  topology.boot_isolated = cpu_list(cpu_dir / "isolated");
  return topology;
}

namespace {
/** Whether `cpu` is online (a gap in the online list is a hot-unplugged CPU). */
bool is_online(const Topology &topology, unsigned cpu) {
  return std::ranges::binary_search(topology.online, cpu);
}

/** The boot-isolated cores as candidates (core 0 and the offline never): those on `node` first when `node` is not -1,
 * then the rest, each in the operator's order. */
std::vector<unsigned> boot_isolated_candidates(const Topology &topology, int node) {
  std::vector<unsigned> candidates;
  for (const int pass : {0, 1}) {
    for (const unsigned cpu : topology.boot_isolated) {
      const bool on_node = node >= 0 && cpu < topology.cores && topology.numa_node[cpu] == node;
      if (cpu != 0 && cpu < topology.cores && is_online(topology, cpu) && (pass == 0 ? on_node : !on_node)) {
        candidates.push_back(cpu);
      }
    }
  }
  return candidates;
}

/** The online CPUs after 0 on `node` (every one when `node` is -1), in order. */
std::vector<unsigned> candidates_on(const Topology &topology, int node) {
  std::vector<unsigned> candidates;
  for (unsigned cpu = 1; cpu < topology.cores; ++cpu) {
    if (is_online(topology, cpu) && (node < 0 || topology.numa_node[cpu] == node)) {
      candidates.push_back(cpu);
    }
  }
  return candidates;
}
}  // namespace

CoreChoice choose_cores(const Topology &topology, IsolationLevel level, KernelIsolatedCores kernel_cores) {
  // The candidates in the order of preference: the boot-isolated cores (PREFER, REQUIRE), then the data NIC's node,
  // then the rest. Core 0 is never one: the boot-time timers and the unpinned interrupts land there.
  std::vector<unsigned> candidates;
  std::string rule;
  if (kernel_cores != KernelIsolatedCores::IGNORE) {
    candidates = boot_isolated_candidates(topology, topology.nic_node);
    rule = "a boot-isolated core";
    if (candidates.empty() && kernel_cores == KernelIsolatedCores::REQUIRE) {
      throw EnvironmentError(
          ErrorCode::ISOLATION,
          "kernel_isolated_cores=REQUIRE but no boot-isolated cores exist (/sys/devices/system/cpu/isolated is empty)");
    }
  }

  if (candidates.empty() && topology.nic_node >= 0) {
    candidates = candidates_on(topology, topology.nic_node);
    rule = fmt::format("the data NIC's NUMA node {}", topology.nic_node);
  }
  if (candidates.empty()) {
    candidates = candidates_on(topology, -1);
    rule = "the first core after 0";
  }
  if (candidates.empty()) {
    throw EnvironmentError(ErrorCode::ISOLATION,
                           fmt::format("no core qualifies on a host of {} CPU(s)", topology.cores));
  }

  // The first candidate is the choice. Under HIGH_PERFORMANCE its SMT siblings are named, to be kept free.
  CoreChoice choice;
  choice.cores = {candidates.front()};
  if (level == IsolationLevel::HIGH_PERFORMANCE) {
    for (const unsigned sibling : topology.siblings[candidates.front()]) {
      if (sibling != candidates.front()) {
        choice.excluded_siblings.push_back(sibling);
      }
    }
  }

  choice.reason = fmt::format("{}, core 0 skipped{}", rule,
                              choice.excluded_siblings.empty() ? ""
                                                               : fmt::format(", the SMT siblings {} kept free",
                                                                             fmt::join(choice.excluded_siblings, ",")));
  return choice;
}

void check_cores(const Topology &topology, std::span<const unsigned> cores, KernelIsolatedCores kernel_cores) {
  if (cores.empty()) {
    throw ConfigError(ErrorCode::ISOLATION,
                      "cores is empty: name the cores, or leave it empty for the choice by topology");
  }

  for (std::size_t i = 0; i < cores.size(); ++i) {
    const unsigned core = cores[i];
    if (std::ranges::find(cores.subspan(0, i), core) != cores.subspan(0, i).end()) {
      throw ConfigError(ErrorCode::ISOLATION, fmt::format("core {} is named twice", core));
    }
    if (core >= topology.cores || !is_online(topology, core)) {
      throw ConfigError(
          ErrorCode::ISOLATION,
          fmt::format("core {} is not online on this host (online: {})", core, fmt::join(topology.online, ",")));
    }
    if (kernel_cores == KernelIsolatedCores::IGNORE
        && std::ranges::find(topology.boot_isolated, core) != topology.boot_isolated.end()) {
      throw ConfigError(
          ErrorCode::ISOLATION,
          fmt::format(
              "core {} is boot-isolated (isolcpus=) and kernel_isolated_cores is IGNORE: the operator reserved it (PREFER adopts it)",
              core));
    }
  }
}

}  // namespace commpass::system
