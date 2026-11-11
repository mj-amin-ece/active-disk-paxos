#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <utility>
#include <vector>

/*
 * The cores' power state under power_level HIGH_THROUGHPUT (layer 3, system). The kernel's PM QoS latency request
 * is held at 0 for the object's life: /dev/cpu_dma_latency open with 0 written, so no core enters a deep sleep
 * state while held. `performance` is written to the `scaling_governor` of every core in the set; the recorded
 * values are written back at destruction. The roots are injectable for a made-up host.
 */

namespace commpass::system {

/** The latency request and the governors held for the instance's life; nothing is thrown: what the host refuses is one
 * WARNING. */
class PowerHold {
 private:
  /** The latency file, open with 0 written; -1 when it could not be held. */
  int m_latency_fd{-1};

  /** Per core of the set with cpufreq: the governor file and the value before, written back at destruction. */
  std::vector<std::pair<std::filesystem::path, std::string>> m_governors;

 public:
  /**
   * Hold the latency request and set the governor of `cores`. A host without cpufreq (a VM) skips the governor
   * silently; a file the host refuses (no root) is skipped, every refusal in one WARNING.
   */
  explicit PowerHold(std::span<const unsigned> cores, const std::filesystem::path &sysfs_root = "/sys",
                     const std::filesystem::path &dev_root = "/dev");

  /** Writes the governors before back and closes the latency file (the kernel drops the request with it). */
  ~PowerHold();
  PowerHold(const PowerHold &) = delete;
  PowerHold &operator=(const PowerHold &) = delete;
  PowerHold(PowerHold &&) = delete;
  PowerHold &operator=(PowerHold &&) = delete;

  /** Whether the latency request is held. */
  [[nodiscard]] bool latency_held() const noexcept { return m_latency_fd >= 0; }

  /** How many cores' governors were set (and will be restored). */
  [[nodiscard]] std::size_t governors_set() const noexcept { return m_governors.size(); }
};

}  // namespace commpass::system
