#include "system/cpu/power.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace commpass;

// The power level's power state on made-up /sys and /dev trees. The governor of each core is written to performance
// and restored, and the PM QoS latency file is held open with 0. Without the permission both are skipped with one
// WARNING and nothing is thrown.
namespace {
struct FakeRoots {
  std::filesystem::path root;

  FakeRoots()
      : root(std::filesystem::temp_directory_path()
             / ("commpass-fake-power-" + std::to_string(getpid()) + "-" + std::to_string(++s_serial))) {
    std::filesystem::create_directories(root / "sys" / "devices" / "system" / "cpu");
    std::filesystem::create_directories(root / "dev");
  }

  ~FakeRoots() { std::filesystem::remove_all(root); }

  FakeRoots(const FakeRoots &) = delete;
  FakeRoots &operator=(const FakeRoots &) = delete;

  [[nodiscard]] std::filesystem::path sys() const { return root / "sys"; }

  [[nodiscard]] std::filesystem::path dev() const { return root / "dev"; }

  /** A CPU with a cpufreq governor file holding `governor`. */
  void cpu(unsigned cpu, const std::string &governor) const {
    const auto directory = sys() / "devices" / "system" / "cpu" / ("cpu" + std::to_string(cpu)) / "cpufreq";
    std::filesystem::create_directories(directory);
    std::ofstream(directory / "scaling_governor") << governor << '\n';
  }

  [[nodiscard]] std::string governor_of(unsigned cpu) const {
    std::ifstream stream(sys() / "devices" / "system" / "cpu" / ("cpu" + std::to_string(cpu)) / "cpufreq"
                         / "scaling_governor");
    std::string line;
    std::getline(stream, line);
    return line;
  }

  /** A writable latency file (a regular file stands in for the character device). */
  void latency_file() const { std::ofstream(dev() / "cpu_dma_latency") << ""; }

  static inline int s_serial{0};
};
}  // namespace

TEST(Power, TheGovernorIsWrittenAndRestoredOnAFakeTree) {
  const FakeRoots roots;
  roots.cpu(0, "schedutil");
  roots.cpu(1, "schedutil");
  roots.cpu(2, "powersave");
  roots.latency_file();

  {
    const system::PowerHold hold(std::vector<unsigned>{1, 2}, roots.sys(), roots.dev());
    EXPECT_TRUE(hold.latency_held());
    EXPECT_EQ(hold.governors_set(), 2U);
    EXPECT_EQ(roots.governor_of(1), "performance");
    EXPECT_EQ(roots.governor_of(2), "performance");
    EXPECT_EQ(roots.governor_of(0), "schedutil") << "a core outside the set is not touched";
  }

  EXPECT_EQ(roots.governor_of(1), "schedutil") << "restored at destruction";
  EXPECT_EQ(roots.governor_of(2), "powersave") << "each core its own value";
}

TEST(Power, AHostWithoutCpufreqSkipsTheGovernorSilently) {
  const FakeRoots roots;  // no cpufreq directory: a VM
  roots.latency_file();

  testing::internal::CaptureStdout();
  {
    const system::PowerHold hold(std::vector<unsigned>{1}, roots.sys(), roots.dev());
    EXPECT_TRUE(hold.latency_held());
    EXPECT_EQ(hold.governors_set(), 0U);
  }

  const std::string out = testing::internal::GetCapturedStdout();
  EXPECT_EQ(out.find("WARNING"), std::string::npos) << out;
}

TEST(Power, WithoutRootTheHoldIsSkippedWithOneWarning) {
  const FakeRoots roots;
  // A directory where the file would be: opening it for writing fails for root too.
  std::filesystem::create_directories(roots.dev() / "cpu_dma_latency");
  std::filesystem::create_directories(roots.sys() / "devices" / "system" / "cpu" / "cpu1" / "cpufreq"
                                      / "scaling_governor");

  testing::internal::CaptureStdout();
  {
    const system::PowerHold hold(std::vector<unsigned>{1}, roots.sys(), roots.dev());
    EXPECT_FALSE(hold.latency_held());
    EXPECT_EQ(hold.governors_set(), 0U);
  }

  const std::string out = testing::internal::GetCapturedStdout();
  std::size_t warnings = 0;
  for (std::size_t at = out.find("WARNING"); at != std::string::npos; at = out.find("WARNING", at + 1)) {
    ++warnings;
  }
  EXPECT_EQ(warnings, 1U) << out;
}
