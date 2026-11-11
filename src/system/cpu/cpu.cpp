#include "system/cpu/cpu.h"

#include "utils/error.h"

#include <algorithm>
#include <cstring>
#include <fmt/format.h>
#include <iostream>
#include <pthread.h>
#include <span>

/*
 * The CPU model's operations (layer 3, system): the isolation of the instance's cores through the cgroups, and a
 * thread pinned. The commpass cgroup is given the set, the away cgroups are moved off it and the siblings kept free.
 */

namespace commpass::system {

std::vector<std::string> CPU::away_cgroups(IsolationLevel level) {
  if (level == IsolationLevel::HIGH_PERFORMANCE) {
    return {"user.slice", "system.slice", "init.scope", "machine.slice"};
  }
  return {"user.slice"};
}

CPU::CPU(IsolationLevel level, std::size_t cores) : m_cores(cores), m_commpass_cgroup(CGroup::create("commpass")) {
  m_commpass_cgroup.attach();

  for (const std::string &name : away_cgroups(level)) {
    try {
      m_isolate_away_cgroups.emplace_back(name);
    } catch (const EnvironmentError &e) {
      if (name != "machine.slice") {  // the one a host may lack
        throw;
      }
      Logger::get().debug("cgroup {} is absent: nothing to move ({})", name, e.what());
    }
  }
}

void CPU::pin_this_thread(const cpu_set_t &cores) {
  if (const int rc = pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cores); rc != 0) {
    throw EnvironmentError(ErrorCode::ISOLATION, fmt::format("Failed to set thread affinity: {}", std::strerror(rc)));
  }
}

std::vector<std::size_t> CPU::this_thread_cores() {
  cpu_set_t cpuset{};
  if (pthread_getaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) != 0) {
    throw EnvironmentError(ErrorCode::ISOLATION, "Failed to get thread affinity");
  }
  std::vector<std::size_t> cores;
  for (std::size_t i = 0; i < CPU_SETSIZE; ++i) {
    if (CPU_ISSET(i, &cpuset)) {
      cores.push_back(i);
    }
  }
  return cores;
}

std::size_t CPU::cores() const noexcept {
  return m_cores;
}

bool CPU::is_isolated_core(std::size_t core) const noexcept {
  return m_isolated_cores.contains(core);
}

void CPU::isolate(std::span<const unsigned> cores, std::span<const unsigned> kept_free) {
  m_isolated_cores.clear();
  for (const unsigned core : cores) {
    m_isolated_cores.insert(core);
  }

  // The away cgroups lose the instance's cores and the siblings it keeps free; the commpass cgroup gets the cores
  // alone.
  std::vector<std::size_t> taken(cores.begin(), cores.end());
  taken.insert(taken.end(), kept_free.begin(), kept_free.end());
  std::ranges::sort(taken);
  taken.erase(std::ranges::unique(taken).begin(), taken.end());
  const auto inverted = utils::invert_interval(taken, std::size_t{0}, m_cores - 1);

  m_commpass_cgroup.assign_cores(m_isolated_cores);
  for (const auto &cgroup : m_isolate_away_cgroups) {
    cgroup.assign_cores(inverted);
  }
}

}  // namespace commpass::system
