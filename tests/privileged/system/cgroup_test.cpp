#include "system/cpu/cgroup.h"
#include "utils/error.h"

#include <csignal>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <gtest/gtest.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace commpass;

namespace {
// A cgroup name per process: two suites on one node must not share one. The destructor deletes it.
std::string group_name(const char *suffix) {
  return fmt::format("commpass_test_{}_{}", getpid(), suffix);
}
}  // namespace

TEST(CGroupTest, AssignedCoresTakeEffect) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "cgroup writes need root";
  }
  const system::CGroupInitializer init;
  const system::CGroup group = system::CGroup::create(group_name("cores"));
  group.assign_cores(std::vector<std::size_t>{0});
  EXPECT_EQ(group.effective_cpus(), "0");
}

TEST(CGroupTest, ARefusedWriteIsAnEnvironmentError) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "cgroup writes need root";
  }

  const system::CGroupInitializer init;
  const system::CGroup group = system::CGroup::create(group_name("cores_refused"));

  // A core this machine does not have: the kernel refuses the write.
  try {
    group.assign_cores(std::vector<std::size_t>{4096});
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::CGROUP_WRITE);
  }
}

// The restore of a populated cgroup whose cpuset.cpus was empty. An empty list means "the parent's set", the
// kernel refuses an empty list on a populated cgroup, and libcgroup writes nothing for one. So the wrapper
// restores the effective set it read when it opened the cgroup. Without that, user.slice stays narrowed after
// every isolated run until a reboot.
TEST(CGroupTest, AnEmptyInitialStateIsRestoredAsTheEffectiveSet) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "cgroup writes need root";
  }

  const system::CGroupInitializer init;
  const std::string parent_name = group_name("cores_restore");
  const std::string child_name = parent_name + "/child";
  const std::string procs = "/sys/fs/cgroup/" + child_name + "/cgroup.procs";
  const system::CGroup parent = system::CGroup::create(parent_name);  // cpuset.cpus empty: the parent's set
  const system::CGroup child = system::CGroup::create(child_name);
  if (!std::filesystem::exists(procs)) {
    GTEST_SKIP() << "no cgroup v2 at /sys/fs/cgroup";
  }
  const std::string all = parent.effective_cpus();

  // A process in the child populates the parent. The kernel then refuses an empty list for it.
  const pid_t pid = fork();
  if (pid == 0) {
    pause();
    _exit(0);
  }
  ASSERT_GT(pid, 0);
  {
    std::ofstream attach(procs);
    attach << pid;
  }

  {
    const system::CGroup opened(parent_name);  // opened populated, its list empty
    opened.assign_cores(std::vector<std::size_t>{0});
    EXPECT_EQ(opened.effective_cpus(), "0");
  }  // the restore
  EXPECT_EQ(parent.effective_cpus(), all) << "the set in force before is back";

  kill(pid, SIGKILL);
  waitpid(pid, nullptr, 0);
}
