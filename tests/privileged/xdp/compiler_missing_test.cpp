// A node without clang: init and the offload stand, since the dispatcher and the redirect are built with the
// library. The first kernel-side routine whose program is not in the store throws `ConfigError`
// (`compiler-missing`). The message names clang, the store and the routine's user-space twin, which needs no
// compiler.
#include "commpass.h"
#include "meta/condition.h"
#include "meta/update.h"
#include "path_without_clang.h"
#include "utils/error.h"
#include "xdp/compiler.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <unistd.h>

using namespace commpass;

namespace {
struct Probe {
  std::uint32_t value;
};

struct Counter : commpass::State {
  std::uint64_t hits{0};
};

/** A fresh, empty store for the test (`COMMPASS_XDP_CACHE`), the variable put back after. */
class TemporaryStore {
 public:
  TemporaryStore() : m_dir(std::filesystem::temp_directory_path() / fmt::format("commpass-empty-store-{}", getpid())) {
    if (const char *current = std::getenv("COMMPASS_XDP_CACHE")) {
      m_previous = current;
    }
    std::filesystem::remove_all(m_dir);
    setenv("COMMPASS_XDP_CACHE", m_dir.c_str(), 1);
  }

  ~TemporaryStore() {
    if (m_previous) {
      setenv("COMMPASS_XDP_CACHE", m_previous->c_str(), 1);
    } else {
      unsetenv("COMMPASS_XDP_CACHE");
    }
    std::filesystem::remove_all(m_dir);
  }

  TemporaryStore(const TemporaryStore &) = delete;
  TemporaryStore &operator=(const TemporaryStore &) = delete;

 private:
  std::filesystem::path m_dir;
  std::optional<std::string> m_previous;
};
}  // namespace

TEST(CompilerMissing, TheFirstKernelRoutineWithoutClangNamesTheTwin) {
  if (geteuid() != 0) {
    GTEST_SKIP() << "a kernel-side routine attaches to lo, which requires root";
  }

  const TemporaryStore store;
  const test_support::PathWithoutClang guard;
  auto instance = Commpass::init("lo");
  const auto counter = instance.create_state<Counter>();
  EXPECT_TRUE(instance.is_kernel_action_supported()) << "the offload is there: it is the compiler that is missing";

  try {
    (void) instance.receive_kernel<Probe>(meta::Condition("{} == 1", &Probe::value),
                                          meta::Updates({meta::Update("{} = {} + 1", &Counter::hits, &Counter::hits)}));
    FAIL() << "a routine was installed without clang and without its object in the store";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::COMPILER_MISSING);
    const std::string what = error.what();
    EXPECT_NE(what.find("receive_kernel"), std::string::npos) << what;
    EXPECT_NE(what.find("twin receive"), std::string::npos) << what;
    EXPECT_NE(what.find("clang"), std::string::npos) << what;
    EXPECT_NE(what.find(xdp::Compiler::cache_dir().string()), std::string::npos) << what;
  }

  EXPECT_TRUE(instance.is_kernel_action_supported()) << "the refusal changed nothing about the offload";
}
