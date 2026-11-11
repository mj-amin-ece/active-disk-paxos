#pragma once

#include "system/cpu/isolation.h"

#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

/*
 * The NIC's interrupt vectors and one vector's affinity (layer 3, system). The queue the configuration names has its
 * interrupt found by the driver's naming under /proc/irq/<n>/ among the vectors of the device. `IrqAffinity` pins it
 * for the life of the instance: the loop's core, or the set's last when the loop spins. At destruction it writes
 * back the list in force before. The roots are injectable for a made-up host.
 */

namespace commpass::system {

/** The device's interrupt vectors (`/sys/class/net/<if>/device/msi_irqs`), ascending; empty when the device has none (a
 * virtual NIC, the loopback). */
[[nodiscard]] std::vector<unsigned> device_irqs(const std::filesystem::path &sysfs_root, const std::string &interface);

/**
 * The interrupt of RX queue `queue` of `interface`. It is found among the device's vectors by the name the driver
 * gives it under `/proc/irq/<n>/`: mlx5 `mlx5_comp<q>@...`, mlx4 `mlx4-<q+1>@...`, virtio-net `virtio<n>-input.<q>`.
 * Nothing when the driver's naming is unknown, the device has no vectors, or the queue has no vector of its own
 * (virtio's shared one).
 */
[[nodiscard]] std::optional<unsigned> queue_irq(const std::filesystem::path &sysfs_root,
                                                const std::filesystem::path &proc_root, const std::string &interface,
                                                const std::string &driver, unsigned queue);

/** The affinity of one interrupt set to `cores` for the object's life (`/proc/irq/<n>/smp_affinity_list`) and restored
 * at destruction. */
class IrqAffinity {
 private:
  unsigned m_irq;
  std::filesystem::path m_file;
  std::string m_before;
  bool m_active{true};

 public:
  /**
   * Reads the list in force for `irq`, then writes `cores` in its place.
   * \throws `EnvironmentError` (`interrupt`) when the list cannot be read or the write is refused (no root, a managed
   * vector).
   */
  IrqAffinity(unsigned irq, std::span<const unsigned> cores, const std::filesystem::path &proc_root = "/proc");

  /** Writes the list in force before back; a refused write is a WARNING. */
  ~IrqAffinity();

  /** Moves the hold with the object: the moved-from one restores nothing. */
  IrqAffinity(IrqAffinity &&other) noexcept;
  IrqAffinity &operator=(IrqAffinity &&) = delete;
  IrqAffinity(const IrqAffinity &) = delete;
  IrqAffinity &operator=(const IrqAffinity &) = delete;

  [[nodiscard]] unsigned irq() const noexcept { return m_irq; }

  /** The list in force before, written back at destruction. */
  [[nodiscard]] const std::string &before() const noexcept { return m_before; }
};

/** What run()'s prologue knows when it places the interrupts: the level, the instance's cores and the siblings kept
 * free, the host's CPU range, the configured queue, whether the loop spins. */
struct InterruptPlan {
  IsolationLevel level{IsolationLevel::NONE};
  std::vector<unsigned> cores;
  std::vector<unsigned> kept_free;
  unsigned total_cores{0};
  std::optional<unsigned> queue;
  bool spins{false};
};

/**
 * Places the interrupts in the `run()` prologue, after the placement. The vector of the configured queue goes on the
 * loop's core, or on the set's last when the loop spins on two or more. It is left where the host has it when the loop
 * spins on its only core. Under HIGH_PERFORMANCE every other vector of the data NIC goes off the instance's cores and
 * the siblings it keeps free. Nothing under NONE. A device without vectors (a virtual NIC, the loopback), a queue
 * without a vector of its own, or a vector the kernel refuses to move is one WARNING. A refused queue vector is skipped
 * by the device-wide move. The holds go into `holds`, restored with it.
 */
void place_interrupts(const InterruptPlan &plan, const std::string &interface, const std::string &driver,
                      std::vector<IrqAffinity> &holds, const std::filesystem::path &sysfs_root = "/sys",
                      const std::filesystem::path &proc_root = "/proc");

}  // namespace commpass::system
