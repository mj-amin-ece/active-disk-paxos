#include "system/cpu/placement.h"

#include "utils/error.h"
#include "utils/logger.h"

#include <cassert>
#include <exception>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <utility>

/*
 * The placement's moments (layer 3, system): the check of an explicit set, the hold and the cgroup at construction;
 * the cores and the pin at `apply`. The restore at destruction undoes both.
 */

namespace commpass::system {

std::atomic<bool> Placement::s_isolation_held{false};

Placement::Placement(const SystemConfiguration &configuration, const Topology &topology)
    : m_configuration(configuration), m_topology(topology) {
  if (m_configuration.isolation_level == IsolationLevel::NONE) {
    return;
  }

  // HIGH_PERFORMANCE moves every sibling cgroup of the root off the instance's cores: a host must keep three.
  if (m_configuration.isolation_level == IsolationLevel::HIGH_PERFORMANCE
      && m_topology.cores < MIN_CORES_HIGH_PERFORMANCE) {
    throw EnvironmentError(
        ErrorCode::TOO_FEW_CORES,
        fmt::format(
            "HIGH_PERFORMANCE needs a host with {} cores or more ({} here): every sibling cgroup of the root is moved off the instance's cores (BALANCED moves user.slice only)",
            MIN_CORES_HIGH_PERFORMANCE, m_topology.cores));
  }

  // An explicit set is checked against the host before any cgroup is touched: a mistake in a list must not cost a
  // cgroup.
  if (!m_configuration.cores.empty()) {
    check_cores(m_topology, m_configuration.cores, m_configuration.kernel_isolated_cores);
  }

  // One instance per process holds the isolation.
  bool expected = false;
  if (!s_isolation_held.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    throw ConfigError(
        ErrorCode::ISOLATION_IN_USE,
        "another instance of this process holds the isolation: one instance per process asks for it, the others run with IsolationLevel::NONE");
  }
  m_holds = true;

  // The affinity in force before any cgroup is touched. Attaching the process to the commpass cgroup makes the
  // kernel reset every thread's mask to the cgroup's effective set, so the save precedes the CPU model.
  m_affinity_before = CPU::this_thread_cores();
  m_pinned_thread = pthread_self();

  // The CPU model creates the commpass cgroup and attaches the process. A failure gives the hold back.
  try {
    m_cpu.emplace(m_configuration.isolation_level, m_topology.cores);
  } catch (...) {
    s_isolation_held.store(false, std::memory_order_release);
    m_holds = false;
    throw;
  }
}

Placement::~Placement() {
  // The CPU model's destructor restores the cgroups first. The commpass cgroup's cpuset narrowed the mask of the
  // thread to the set, so the wider mask takes only once it is gone. Then the affinity of the thread `apply()`
  // pinned; the hold goes last.
  m_cpu.reset();
  if (m_affinity_before.has_value() && pthread_equal(m_pinned_thread, pthread_self()) != 0) {
    try {
      CPU::pin_this_thread(CPU::make_cpuset(*m_affinity_before));
      Logger::get().debug("the thread's affinity restored to {}", fmt::join(*m_affinity_before, ","));
    } catch (const std::exception &e) {  // a destructor says what it can
      Logger::get().warning("the thread's affinity was not restored: {}", e.what());
    }
  }
  if (m_holds) {
    s_isolation_held.store(false, std::memory_order_release);
  }
}

void Placement::apply() {
  if (m_configuration.isolation_level == IsolationLevel::NONE) {
    Logger::get().debug("Commpass is running without any core isolation.");
    return;
  }
  assert(m_cpu.has_value() && "created with the configuration, for every level but NONE");
  CPU &cpu = *m_cpu;

  // The first call settles the cores (the configuration's, or the choice by topology) and isolates them.
  if (m_cores.empty()) {
    std::vector<unsigned> kept_free;
    if (!m_configuration.cores.empty()) {
      m_cores = m_configuration.cores;
      Logger::get().info("cores {} (the configuration's)", fmt::join(m_cores, ","));
    } else {
      CoreChoice choice =
          choose_cores(m_topology, m_configuration.isolation_level, m_configuration.kernel_isolated_cores);
      m_cores = std::move(choice.cores);
      kept_free = std::move(choice.excluded_siblings);
      Logger::get().info("cores {} ({})", fmt::join(m_cores, ","), choice.reason);
    }
    m_kept_free = kept_free;
    cpu.isolate(m_cores, kept_free);
  }

  CPU::pin_this_thread(CPU::make_cpuset(m_cores.front()));
  Logger::get().debug("Main thread running on cores {}", fmt::join(CPU::this_thread_cores(), ","));
}

std::size_t Placement::dedicated_core() const {
  if (m_cores.empty()) {
    throw LogicError(ErrorCode::BAD_ARGUMENT, "no dedicated core: apply() has not run, or the isolation level is NONE");
  }
  return m_cores.front();
}

}  // namespace commpass::system
