#include "system/nic/queue_interrupt.h"

#include "utils/error.h"
#include "utils/intervals.h"
#include "utils/logger.h"

#include <algorithm>
#include <cassert>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <optional>
#include <string>

/*
 * The paths of the vectors (layer 3, system): the device's list, the match of a vector's action name against the
 * names the driver gives, the affinity file read and written.
 */

namespace commpass::system {

namespace {
/** Whether the action name `entry` of a vector is the one the driver gives RX queue `queue`. */
bool names_queue(const std::string &driver, const std::string &entry, unsigned queue) {
  if (driver.starts_with("mlx5")) {
    return entry.starts_with(fmt::format("mlx5_comp{}@", queue));
  }
  if (driver.starts_with("mlx4")) {
    return entry.starts_with(fmt::format("mlx4-{}@", queue + 1));
  }
  if (driver == "virtio_net") {
    const std::string suffix = fmt::format("-input.{}", queue);
    return entry.starts_with("virtio") && entry.size() > suffix.size() && entry.ends_with(suffix);
  }
  return false;
}

/** The file's first line, or nothing. */
std::optional<std::string> first_line(const std::filesystem::path &path) {
  std::ifstream input(path);
  std::string line;
  if (!input.is_open() || !std::getline(input, line)) {
    return std::nullopt;
  }
  return line;
}
}  // namespace

std::vector<unsigned> device_irqs(const std::filesystem::path &sysfs_root, const std::string &interface) {
  std::vector<unsigned> irqs;
  const auto dir = sysfs_root / "class" / "net" / interface / "device" / "msi_irqs";
  std::error_code error;
  if (!std::filesystem::is_directory(dir, error)) {
    return irqs;
  }
  for (const auto &entry : std::filesystem::directory_iterator(dir, error)) {
    const std::string name = entry.path().filename().string();
    if (!name.empty() && std::ranges::all_of(name, [](char letter) {
          return std::isdigit(static_cast<unsigned char>(letter)) != 0;
        })) {
      irqs.push_back(static_cast<unsigned>(std::stoul(name)));
    }
  }
  std::ranges::sort(irqs);
  return irqs;
}

std::optional<unsigned> queue_irq(const std::filesystem::path &sysfs_root, const std::filesystem::path &proc_root,
                                  const std::string &interface, const std::string &driver, unsigned queue) {
  for (const unsigned irq : device_irqs(sysfs_root, interface)) {
    std::error_code error;
    const auto dir = proc_root / "irq" / std::to_string(irq);
    if (!std::filesystem::is_directory(dir, error)) {
      continue;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, error)) {
      if (entry.is_directory(error) && names_queue(driver, entry.path().filename().string(), queue)) {
        return irq;
      }
    }
  }
  return std::nullopt;
}

IrqAffinity::IrqAffinity(unsigned irq, std::span<const unsigned> cores, const std::filesystem::path &proc_root)
    : m_irq(irq), m_file(proc_root / "irq" / std::to_string(irq) / "smp_affinity_list") {
  const auto before = first_line(m_file);
  if (!before.has_value()) {
    throw EnvironmentError(ErrorCode::INTERRUPT, fmt::format("interrupt {}: {} cannot be read", irq, m_file.string()));
  }
  m_before = *before;

  const std::string list = utils::interval_to_string(cores);
  std::ofstream output(m_file);
  output << list;
  output.flush();
  if (!output) {
    throw EnvironmentError(
        ErrorCode::INTERRUPT,
        fmt::format("interrupt {}: writing {} to {} was refused (no root, or a vector the kernel manages)", irq, list,
                    m_file.string()));
  }
}

IrqAffinity::IrqAffinity(IrqAffinity &&other) noexcept
    : m_irq(other.m_irq), m_file(std::move(other.m_file)), m_before(std::move(other.m_before)),
      m_active(other.m_active) {
  other.m_active = false;
}

IrqAffinity::~IrqAffinity() {
  if (!m_active) {
    return;
  }
  std::ofstream output(m_file);
  output << m_before;
  output.flush();
  if (!output) {  // a destructor says what it can
    Logger::get().warning("interrupt {}: restoring {} to {} was refused", m_irq, m_before, m_file.string());
  }
}

namespace {
/**
 * The configured queue's interrupt: on the loop's core when the loop blocks or polls for the grace (the wake-up
 * local). The set's last when the loop spins and the set has two or more. Left where the host has it when
 * the loop spins on its only core: a spinner needs no wake-up, and the vector's handler and softirq on that core
 * preempt it.
 * \return the queue's vector, known or moved, for the device-wide move to skip; nullopt when the queue has none
 */
std::optional<unsigned> place_queue_interrupt(const InterruptPlan &plan, const std::string &interface,
                                              const std::string &driver, std::vector<IrqAffinity> &holds,
                                              const std::filesystem::path &sysfs_root,
                                              const std::filesystem::path &proc_root) {
  assert(plan.queue.has_value() && "the caller places an interrupt only for a configured queue");
  const unsigned queue = *plan.queue;
  const std::optional<unsigned> irq = queue_irq(sysfs_root, proc_root, interface, driver, queue);
  if (!irq.has_value()) {
    Logger::get().warning("queue {} of {} ({}): no interrupt vector of its own: its interrupt is not moved", queue,
                          interface, driver);
    return std::nullopt;
  }

  if (plan.spins && plan.cores.size() < 2) {
    Logger::get().info("queue {}'s interrupt {} stays where the host has it: the loop spins on its only core {}", queue,
                       *irq, plan.cores.front());
    return irq;
  }

  const unsigned target = plan.spins ? plan.cores.back() : plan.cores.front();
  try {
    holds.emplace_back(*irq, std::span<const unsigned>{&target, 1}, proc_root);
  } catch (const EnvironmentError &e) {
    Logger::get().warning("queue {}'s interrupt {} stays where it is: {}", queue, *irq, e.what());
    return irq;  // known: the device-wide move leaves it alone too
  }

  Logger::get().info("queue {}'s interrupt {} on core {} ({})", queue, *irq, target,
                     target == plan.cores.front() ? "the loop's core" : "the set's last: the loop spins on the first");
  return irq;
}

/** HIGH_PERFORMANCE: every other vector of the device off the instance's cores and the siblings it keeps free; a
 * refused move ends the pass with a WARNING. */
void move_device_interrupts(const InterruptPlan &plan, const std::string &interface, const std::vector<unsigned> &irqs,
                            std::optional<unsigned> steered, std::vector<IrqAffinity> &holds,
                            const std::filesystem::path &proc_root) {
  std::vector<unsigned> away;
  for (unsigned cpu = 0; cpu < plan.total_cores; ++cpu) {
    if (std::ranges::find(plan.cores, cpu) == plan.cores.end()
        && std::ranges::find(plan.kept_free, cpu) == plan.kept_free.end()) {
      away.push_back(cpu);
    }
  }

  std::size_t moved = 0;
  for (const unsigned irq : irqs) {
    if (steered.has_value() && irq == *steered) {
      continue;
    }
    try {
      holds.emplace_back(irq, away, proc_root);
      ++moved;
    } catch (const EnvironmentError &e) {
      Logger::get().warning("the interrupts of {} stay where they are after {} moved: {}", interface, moved, e.what());
      break;
    }
  }

  Logger::get().info("{} interrupt(s) of {} moved off cores {}", moved, interface, fmt::join(plan.cores, ","));
}
}  // namespace

void place_interrupts(const InterruptPlan &plan, const std::string &interface, const std::string &driver,
                      std::vector<IrqAffinity> &holds, const std::filesystem::path &sysfs_root,
                      const std::filesystem::path &proc_root) {
  if (plan.level == IsolationLevel::NONE || plan.cores.empty()) {
    return;
  }

  const std::vector<unsigned> irqs = device_irqs(sysfs_root, interface);
  if (irqs.empty()) {
    if (plan.queue.has_value()) {
      Logger::get().warning(
          "queue {} of {}: the device has no interrupt vectors (a virtual NIC): its interrupt is not moved",
          *plan.queue, interface);
    }
    return;
  }

  const std::optional<unsigned> steered = plan.queue.has_value()
      ? place_queue_interrupt(plan, interface, driver, holds, sysfs_root, proc_root)
      : std::nullopt;
  if (plan.level == IsolationLevel::HIGH_PERFORMANCE) {
    move_device_interrupts(plan, interface, irqs, steered, holds, proc_root);
  }
}

}  // namespace commpass::system
