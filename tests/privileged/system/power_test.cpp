#include "commpass.h"
#include "system/configuration.h"
#include "system/cpu/power.h"

#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

// The power state on the host, as root. While the hold lives, the PM QoS latency request is held at 0 and the
// core's governor is at performance. Afterwards both read the values before. The instance holds the power state
// for its life under power_level HIGH_THROUGHPUT.
namespace {
/** The kernel's current CPU latency limit (the aggregate of every request), in µs; -1 when unreadable. */
std::int32_t latency_limit() {
  const int fd = ::open("/dev/cpu_dma_latency", O_RDONLY);
  if (fd < 0) {
    return -1;
  }

  std::int32_t value = -1;
  const ssize_t got = ::read(fd, &value, sizeof(value));
  ::close(fd);
  return std::cmp_equal(got, sizeof(value)) ? value : -1;
}

std::string governor_of(unsigned cpu) {
  std::ifstream stream("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpufreq/scaling_governor");
  std::string line;
  std::getline(stream, line);
  return line;
}
}  // namespace

TEST(Power, PowerHoldsTheLatencyRequestAndTheGovernor) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the latency file and the governor need root";
  }
  if (!std::filesystem::exists("/dev/cpu_dma_latency")) {
    GTEST_SKIP() << "no /dev/cpu_dma_latency";
  }

  const std::int32_t before = latency_limit();
  const bool cpufreq = std::filesystem::exists("/sys/devices/system/cpu/cpu1/cpufreq/scaling_governor");
  const std::string governor_before = cpufreq ? governor_of(1) : "";

  {
    const system::PowerHold hold(std::vector<unsigned>{1});
    EXPECT_TRUE(hold.latency_held());
    EXPECT_EQ(latency_limit(), 0) << "no deep sleep state while held";
    if (cpufreq) {
      EXPECT_EQ(hold.governors_set(), 1U);
      EXPECT_EQ(governor_of(1), "performance");
    } else {
      EXPECT_EQ(hold.governors_set(), 0U) << "no cpufreq on this host";
    }
  }

  EXPECT_EQ(latency_limit(), before) << "the request released";
  if (cpufreq) {
    EXPECT_EQ(governor_of(1), governor_before) << "the governor before, after";
  }
}

TEST(Power, TheInstanceHoldsThePowerStateForItsLifeUnderHighThroughput) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "the latency file needs root";
  }
  if (!std::filesystem::exists("/dev/cpu_dma_latency")) {
    GTEST_SKIP() << "no /dev/cpu_dma_latency";
  }

  const std::int32_t before = latency_limit();
  std::int32_t during = -1;

  {
    auto instance =
        Commpass::init("lo", {}, Commpass::Options{.system = {.power_level = async::Policy::HIGH_THROUGHPUT}});
    (void) instance.timeout(1ms, async::Policy::LOW_POWER, [&] {
      during = latency_limit();
      instance.stop();
    });
    instance.run();
    EXPECT_EQ(during, 0) << "held while the loop runs";
    EXPECT_EQ(latency_limit(), 0) << "held until the instance is gone, not until run() returns";
  }
  EXPECT_EQ(latency_limit(), before);

  // Under another level the instance holds nothing.
  {
    auto plain =
        Commpass::init("lo", {}, Commpass::Options{.system = {.power_level = async::Policy::BALANCED}, .port = 13621});
    (void) plain.timeout(1ms, async::Policy::LOW_POWER, [&] { plain.stop(); });
    plain.run();
    EXPECT_EQ(latency_limit(), before) << "no hold under another level";
  }
}
