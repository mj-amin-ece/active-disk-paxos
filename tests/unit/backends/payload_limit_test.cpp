#include "backends/afxdp/frame_limit.h"
#include "backends/payload_limit.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <string>

using namespace commpass;

// A payload exactly at a backend's limit is accepted. One byte more throws `ConfigError` (`payload-too-large`) with
// the limit in the message.
TEST(PayloadLimit, ExactlyTheLimitIsAcceptedOneByteMoreIsNot) {
  EXPECT_NO_THROW(backends::check_payload(1500, 1500, "the UDP backend's send slot"));
  try {
    backends::check_payload(1501, 1500, "the UDP backend's send slot");
    FAIL() << "one byte over the limit must be refused";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::PAYLOAD_TOO_LARGE);  // the code is the API; the message is the human's
  }
}

TEST(PayloadLimit, AfxdpFollowsTheMtuAndTheFrame) {
  // 1500-byte MTU: 1500 - 20 (IP) - 8 (UDP) - 8 (the frame header, payload from IP's view) = 1464 bytes per frame.
  EXPECT_EQ(backends::afxdp::payload_limit(1500, 4096), 1464U);
  // A jumbo MTU is capped by the 4096-byte UMEM frame less the 14-byte Ethernet header.
  EXPECT_EQ(backends::afxdp::payload_limit(9000, 4096), 4096U - 14U - 28U - 8U);
}
