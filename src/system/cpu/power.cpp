#include "system/cpu/power.h"

#include "utils/logger.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <optional>
#include <string>
#include <unistd.h>

/*
 * The two kinds of file the power hold touches (layer 3, system). The latency device is written once and kept open.
 * The governor file of each core is read, then written.
 */

namespace commpass::system {

namespace {
/** The file's first line, or nothing when it cannot be read (a directory where a file should be). */
std::optional<std::string> first_line(const std::filesystem::path &path) {
  std::ifstream input(path);
  std::string line;
  if (!input.is_open() || !std::getline(input, line)) {
    return std::nullopt;
  }
  return line;
}

/** Write `text` to `path`; false when the host refuses. */
bool write_text(const std::filesystem::path &path, const std::string &text) {
  std::ofstream output(path);
  output << text;
  output.flush();
  return static_cast<bool>(output);
}
}  // namespace

PowerHold::PowerHold(std::span<const unsigned> cores, const std::filesystem::path &sysfs_root,
                     const std::filesystem::path &dev_root) {
  std::vector<std::string> refused;

  // The latency request: 0 is written to the device, and the descriptor stays open for the hold's life.
  const std::filesystem::path latency = dev_root / "cpu_dma_latency";
  std::error_code error;
  if (std::filesystem::exists(latency, error)) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the kernel's file API
    m_latency_fd = ::open(latency.c_str(), O_RDWR | O_CLOEXEC);
    if (m_latency_fd < 0) {
      refused.push_back(fmt::format("the latency request ({}: {})", latency.string(), std::strerror(errno)));
    } else {
      const std::int32_t none = 0;
      if (::write(m_latency_fd, &none, sizeof(none)) != static_cast<ssize_t>(sizeof(none))) {
        refused.push_back(fmt::format("the latency request ({}: {})", latency.string(), std::strerror(errno)));
        ::close(m_latency_fd);
        m_latency_fd = -1;
      }
    }
  } else {
    Logger::get().debug("power level HIGH_THROUGHPUT: no {} on this host: no latency request", latency.string());
  }

  // The governor of every core that has cpufreq. The value before is kept for the restore.
  std::vector<unsigned> set;
  for (const unsigned core : cores) {
    const std::filesystem::path file =
        sysfs_root / "devices" / "system" / "cpu" / fmt::format("cpu{}", core) / "cpufreq" / "scaling_governor";
    if (!std::filesystem::exists(file, error)) {
      continue;  // no cpufreq (a VM): nothing to set
    }
    const std::optional<std::string> before = first_line(file);
    if (!before.has_value() || !write_text(file, "performance")) {
      refused.push_back(fmt::format("the governor of core {}", core));
      continue;
    }
    m_governors.emplace_back(file, *before);
    set.push_back(core);
  }

  // One line for the whole hold: a warning that names every refusal, or what is held.
  if (!refused.empty()) {
    Logger::get().warning(
        "power level HIGH_THROUGHPUT: skipped {} (the cores' power state needs root): the loop's wait floor holds",
        fmt::join(refused, ", "));
  } else {
    Logger::get().info("power level HIGH_THROUGHPUT: the latency request {}{}", latency_held() ? "held at 0" : "absent",
                       set.empty() ? ""
                                   : fmt::format(", the governor of core(s) {} at performance", fmt::join(set, ",")));
  }
}

PowerHold::~PowerHold() {
  for (const auto &[file, before] : m_governors) {
    if (!write_text(file, before)) {  // a destructor says what it can
      Logger::get().warning("power level HIGH_THROUGHPUT: restoring the governor {} to {} was refused", file.string(),
                            before);
    }
  }
  if (m_latency_fd >= 0) {
    ::close(m_latency_fd);  // the kernel drops the request with the file
  }
}

}  // namespace commpass::system
