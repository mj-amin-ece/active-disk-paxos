#include "system/kernel.h"

#include "utils/error.h"

#include <sstream>
#include <sys/utsname.h>
#include <tuple>

/*
 * The kernel version's parsing and ordering (layer 3, system): the three numbers out of `uname`'s release text,
 * compared as a tuple.
 */

namespace commpass::system {

KernelVersion::KernelVersion(std::string version) : m_version(std::move(version)) {
  // "6.6.4-arch1-1": the major, the minor and the patch are the first three dot-separated numbers; the suffix
  // after the patch ("4-arch1-1" parses as 4) is the distribution's and plays no part.
  std::istringstream release(m_version);
  std::string number;
  int *const fields[] = {&m_major, &m_minor, &m_patch};
  for (int *const field : fields) {
    if (!std::getline(release, number, '.')) {
      break;
    }
    *field = std::stoi(number);
  }
}

KernelVersion::KernelVersion(int major_release, int minor_release, int patch_release)
    : m_major(major_release), m_minor(minor_release), m_patch(patch_release) {}

std::strong_ordering KernelVersion::operator<=>(const KernelVersion &other) const noexcept {
  return std::tie(m_major, m_minor, m_patch) <=> std::tie(other.m_major, other.m_minor, other.m_patch);
}

bool KernelVersion::operator==(const KernelVersion &other) const noexcept {
  return std::tie(m_major, m_minor, m_patch) == std::tie(other.m_major, other.m_minor, other.m_patch);
}

std::strong_ordering KernelVersion::operator<=>(const std::string &version) const {
  return *this <=> KernelVersion(std::string(version));
}

bool KernelVersion::operator==(const std::string &version) const {
  return *this == KernelVersion(std::string(version));
}

std::string KernelVersion::to_string() const {
  if (m_version.empty()) {
    return std::to_string(m_major) + "." + std::to_string(m_minor) + "." + std::to_string(m_patch);
  }
  return m_version;
}

Kernel::Kernel() {
  struct utsname names{};
  if (uname(&names) == -1) {
    throw EnvironmentError(ErrorCode::HOST_QUERY, "Failed to get kernel version");
  }
  m_version = KernelVersion(names.release);
}

KernelVersion Kernel::version() const {
  return m_version;
}

}  // namespace commpass::system
