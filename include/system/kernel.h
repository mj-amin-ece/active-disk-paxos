#pragma once

#include <compare>
#include <string>

/*
 * The running kernel (layer 3, system): its version, parsed from `uname`. It compares with another version or with
 * one written as text ("5.7"), for the checks that depend on a kernel feature's age. The XDP and AF_XDP
 * capabilities are probed through libbpf (`LocalSystem`), not read from here.
 */

namespace commpass::system {

/** A kernel version as its three numbers (major, minor, patch), kept with the text it was parsed from. */
class KernelVersion {
 private:
  int m_major{};
  int m_minor{};
  int m_patch{};

  /** The text the version was parsed from ("5.4.0-42-generic"), empty when built from numbers. */
  std::string m_version;

 public:
  /** 0.0.0. */
  explicit KernelVersion() = default;

  /**
   * Parsed from text: the first three dot-separated numbers ("5.4.0-42-generic" is 5.4.0); missing ones are 0.
   * Throws what `std::stoi` throws: `std::invalid_argument` on a field that is not a number, `std::out_of_range` on
   * one past `int`. A release string is the kernel's, never a user's word.
   */
  explicit KernelVersion(std::string version);

  /** The version `major_release.minor_release.patch_release`. It keeps no text: `to_string()` prints the three
   * numbers. */
  explicit KernelVersion(int major_release, int minor_release = 0, int patch_release = 0);

  /** The text it was parsed from, or "major.minor.patch" when built from numbers. */
  [[nodiscard]] std::string to_string() const;

  /** Ordered by (major, minor, patch); the text plays no part. */
  [[nodiscard]] std::strong_ordering operator<=>(const KernelVersion &other) const noexcept;

  /** The same three numbers, whatever the text. */
  [[nodiscard]] bool operator==(const KernelVersion &other) const noexcept;

  /** Compared with the version the text names (`version >= "5.7"`). */
  [[nodiscard]] std::strong_ordering operator<=>(const std::string &version) const;

  /** The same three numbers as the version the text names. */
  [[nodiscard]] bool operator==(const std::string &version) const;
};

/**
 * The kernel of the running host: its version. The kernel's features are probed at runtime through libbpf
 * (`LocalSystem::is_xdp_supported`, `LocalSystem::is_af_xdp_supported`), not read from its configuration.
 */
class Kernel {
 private:
  KernelVersion m_version;

 public:
  /** The running kernel, from `uname`. \throws `EnvironmentError` (`host-query`) when `uname` fails. */
  Kernel();

  /** The running kernel's version. */
  [[nodiscard]] KernelVersion version() const;
};

}  // namespace commpass::system
