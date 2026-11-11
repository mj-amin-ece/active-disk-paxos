#include "system/kernel.h"

#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

using commpass::system::KernelVersion;

// KernelVersion gates the mlx5 AF_XDP kernel rule (backends/afxdp/kernel_rule.h); these pin the parse and the order
// the rule relies on.
TEST(KernelVersion, ParsesAReleaseString) {
  const KernelVersion version("6.8.0-45-generic");
  EXPECT_EQ(version.to_string(), "6.8.0-45-generic");
  EXPECT_TRUE(version == "6.8.0");
  EXPECT_TRUE(version >= KernelVersion(6, 8));
  EXPECT_TRUE(version < KernelVersion(6, 17));
}

TEST(KernelVersion, OrdersByMajorMinorPatch) {
  EXPECT_TRUE(KernelVersion(7, 2, 8) > KernelVersion(6, 17));
  EXPECT_TRUE(KernelVersion(6, 17) >= "6.17");
  EXPECT_TRUE(KernelVersion(6, 17, 1) > "6.17");
  EXPECT_FALSE(KernelVersion(6, 16, 9) >= KernelVersion(6, 17));
  EXPECT_TRUE(KernelVersion(6, 17) <= KernelVersion(6, 17, 0));
}

TEST(KernelVersion, TheRunningKernelParses) {
  const commpass::system::Kernel kernel;
  // 5.7 made SO_BINDTODEVICE unprivileged. It is the oldest kernel this tree runs on.
  EXPECT_TRUE(kernel.version() > KernelVersion(5, 7));
}

// The two refusals of the parse, both thrown by `std::stoi`: a field that is not a number, and one past int.
TEST(KernelVersion, AFieldThatIsNotANumberOrPastIntIsRefused) {
  EXPECT_THROW(KernelVersion("x.y.z"), std::invalid_argument);
  EXPECT_THROW(KernelVersion("99999999999.0.0"), std::out_of_range);
}
