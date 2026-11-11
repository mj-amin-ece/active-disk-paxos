#include "backends/rdma/ibutils.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <string>

using namespace commpass;

// A device name no host has: the opener throws `EnvironmentError` (`verbs-setup`) and frees the device list it
// walked. The asan build's leak check is the proof: a list left behind on the refusal path shows there.
TEST(IbUtils, AnUnknownDeviceIsRefusedWithoutLeakingTheList) {
  EXPECT_THROW((void) backends::rdma::open_device("commpass-no-such-device"), EnvironmentError);
}
