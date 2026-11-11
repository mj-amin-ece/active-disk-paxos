#include "commpass.h"

#include <bpf/libbpf.h>
#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace commpass;

// A process that dies with its XDP program attached must not leave it on the NIC, where it would stay until
// someone ran `ip link set xdp off`. With a link, the kernel detaches when the last descriptor closes, _exit
// included.
TEST(XdpLink, ACrashedProcessLeavesNoProgramBehind) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0 || geteuid() != 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }

  const int ifindex = static_cast<int>(if_nametoindex(iface_env));
  const pid_t child = fork();
  ASSERT_GE(child, 0);
  if (child == 0) {
    Commpass instance = Commpass::init(std::string(iface_env));
    const auto &dispatcher = instance.xdp_dispatcher();  // attaches
    (void) dispatcher;
    _exit(0);  // no destructors: the crash
  }

  int status = 0;
  ASSERT_EQ(waitpid(child, &status, 0), child);
  ASSERT_TRUE(WIFEXITED(status));

  unsigned prog_id = 1;
  ASSERT_EQ(bpf_xdp_query_id(ifindex, 0, &prog_id), 0);
  EXPECT_EQ(prog_id, 0U) << "an XDP program is still attached after the child died";
}
