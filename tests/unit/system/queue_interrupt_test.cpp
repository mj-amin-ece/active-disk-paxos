#include "system/nic/queue_interrupt.h"
#include "utils/error.h"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <unistd.h>
#include <vector>

using namespace commpass;

// The interrupt of a queue on made-up /sys and /proc trees. It is found by the driver's naming among the device's
// vectors. Its affinity is written for the life of the object and restored at destruction.
namespace {
struct FakeTrees {
  std::filesystem::path root;

  FakeTrees()
      : root(std::filesystem::temp_directory_path()
             / ("commpass-fake-irq-" + std::to_string(getpid()) + "-" + std::to_string(++s_serial))) {
    std::filesystem::create_directories(root / "sys" / "class" / "net");
    std::filesystem::create_directories(root / "proc" / "irq");
  }

  ~FakeTrees() { std::filesystem::remove_all(root); }

  FakeTrees(const FakeTrees &) = delete;
  FakeTrees &operator=(const FakeTrees &) = delete;

  [[nodiscard]] std::filesystem::path sys() const { return root / "sys"; }

  [[nodiscard]] std::filesystem::path proc() const { return root / "proc"; }

  /** A device `interface` with the vectors `irqs`, each named `names[i]` under /proc/irq/<n>/ with the affinity
   * `affinity`. */
  void device(const std::string &interface, const std::vector<unsigned> &irqs, const std::vector<std::string> &names,
              const std::string &affinity) const {
    const auto msi = sys() / "class" / "net" / interface / "device" / "msi_irqs";
    std::filesystem::create_directories(msi);
    for (std::size_t i = 0; i < irqs.size(); ++i) {
      std::ofstream(msi / std::to_string(irqs[i])) << "msix\n";
      const auto irq_directory = proc() / "irq" / std::to_string(irqs[i]);
      std::filesystem::create_directories(irq_directory / names[i]);
      std::ofstream(irq_directory / "smp_affinity_list") << affinity << '\n';
    }
  }

  [[nodiscard]] std::string affinity_of(unsigned irq) const {
    std::ifstream stream(proc() / "irq" / std::to_string(irq) / "smp_affinity_list");
    std::string line;
    std::getline(stream, line);
    return line;
  }

  static inline int s_serial{0};
};
}  // namespace

TEST(QueueInterrupt, TheIrqIsFoundByTheDriversNaming) {
  const FakeTrees trees;
  trees.device("mlx5", {56, 57, 87},
               {"mlx5_async0@pci:0000:03:00.1", "mlx5_comp0@pci:0000:03:00.1", "mlx5_comp1@pci:0000:03:00.1"}, "0-19");
  trees.device("mlx4", {36, 37, 38}, {"mlx4-async@pci:0000:08:00.0", "mlx4-1@0000:08:00.0", "mlx4-2@0000:08:00.0"},
               "0");
  trees.device("virtio", {24, 25, 26}, {"virtio1-config", "virtio1-input.0", "virtio1-output.0"}, "0-3");

  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx5", "mlx5_core", 0), std::optional<unsigned>{57});
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx5", "mlx5_core", 1), std::optional<unsigned>{87});
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx4", "mlx4_en", 0), std::optional<unsigned>{37});
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx4", "mlx4_en", 1), std::optional<unsigned>{38});
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "virtio", "virtio_net", 0), std::optional<unsigned>{25});

  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx5", "mlx5_core", 7), std::nullopt) << "no such queue";
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "mlx5", "e1000e", 0), std::nullopt)
      << "a driver the table does not know";
  EXPECT_EQ(system::queue_irq(trees.sys(), trees.proc(), "nothing", "mlx5_core", 0), std::nullopt) << "no device";

  EXPECT_EQ(system::device_irqs(trees.sys(), "mlx5"), (std::vector<unsigned>{56, 57, 87}));
  EXPECT_TRUE(system::device_irqs(trees.sys(), "nothing").empty());
}

TEST(QueueInterrupt, TheAffinityIsWrittenAndRestored) {
  const FakeTrees trees;
  trees.device("mlx5", {57}, {"mlx5_comp0@pci:0000:03:00.1"}, "0-19");

  {
    const system::IrqAffinity hold(57, std::vector<unsigned>{3}, trees.proc());
    EXPECT_EQ(trees.affinity_of(57), "3");
    EXPECT_EQ(hold.before(), "0-19");
  }
  EXPECT_EQ(trees.affinity_of(57), "0-19") << "restored at destruction";

  {
    const system::IrqAffinity hold(57, std::vector<unsigned>{0, 1, 3}, trees.proc());
    EXPECT_EQ(trees.affinity_of(57), "0-1,3") << "a list as the kernel writes one";
  }

  try {
    const system::IrqAffinity missing(999, std::vector<unsigned>{0}, trees.proc());
    FAIL() << "an interrupt that does not exist";
  } catch (const EnvironmentError &e) {
    EXPECT_EQ(e.code(), ErrorCode::INTERRUPT);
  }
}

// The interrupt placement of the prologue of run() on made-up trees. The queue's vector is refused (a directory
// where its affinity file should be). The device-wide move of HIGH_PERFORMANCE skips it and warns once, and moves
// the device's other vector off the cores.
TEST(QueueInterrupt, ARefusedQueueVectorIsSkippedByTheDeviceWideMove) {
  const FakeTrees trees;
  trees.device("mlx5", {57, 87}, {"mlx5_comp0@pci:0000:03:00.1", "mlx5_comp1@pci:0000:03:00.1"}, "0-3");
  std::filesystem::remove(trees.proc() / "irq" / "57" / "smp_affinity_list");
  std::filesystem::create_directories(trees.proc() / "irq" / "57" / "smp_affinity_list");  // the write refused

  std::vector<system::IrqAffinity> holds;
  const system::InterruptPlan plan{.level = system::IsolationLevel::HIGH_PERFORMANCE,
                                   .cores = {1},
                                   .kept_free = {},
                                   .total_cores = 4,
                                   .queue = 0,
                                   .spins = false};

  testing::internal::CaptureStdout();
  system::place_interrupts(plan, "mlx5", "mlx5_core", holds, trees.sys(), trees.proc());
  const std::string out = testing::internal::GetCapturedStdout();

  ASSERT_EQ(holds.size(), 1U) << "the other vector, once";
  EXPECT_EQ(holds.front().irq(), 87U);
  EXPECT_EQ(trees.affinity_of(87), "0,2-3") << "off core 1";

  std::size_t warnings = 0;
  for (std::size_t at = out.find("WARNING"); at != std::string::npos; at = out.find("WARNING", at + 1)) {
    ++warnings;
  }
  EXPECT_EQ(warnings, 1U) << out;
}
