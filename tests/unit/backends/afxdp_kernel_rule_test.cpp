#include "backends/afxdp/kernel_rule.h"
#include "system/kernel.h"

#include <gtest/gtest.h>
#include <string>

using namespace commpass;

// The kernel version serves the AF_XDP rule the provisioning play encodes
// (prepare.yaml: mlx5 needs 6.17 for the RX fix), as a warning.
TEST(AfxdpKernelRule, Mlx5BelowSixSeventeenWarnsNamingTheRule) {
  const auto warning =
      backends::afxdp::afxdp_kernel_warning("mlx5_core", system::KernelVersion(std::string("6.8.0-45-generic")));
  ASSERT_TRUE(warning.has_value());
  EXPECT_NE(warning->find("6.17"), std::string::npos) << *warning;
  EXPECT_NE(warning->find("mlx5e_post_rx_wqes"), std::string::npos) << *warning;
}

TEST(AfxdpKernelRule, OtherDriversAndNewerKernelsAreQuiet) {
  EXPECT_FALSE(backends::afxdp::afxdp_kernel_warning("mlx5_core", system::KernelVersion(6, 17)).has_value());
  EXPECT_FALSE(backends::afxdp::afxdp_kernel_warning("virtio_net", system::KernelVersion(5, 15)).has_value());
  EXPECT_FALSE(backends::afxdp::afxdp_kernel_warning("", system::KernelVersion(6, 8)).has_value());
}
