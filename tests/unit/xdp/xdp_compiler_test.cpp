#include "have_clang.h"
#include "path_without_clang.h"
#include "utils/error.h"
#include "xdp/compiler.h"

#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace commpass;
using test_support::have_clang;

namespace {
constexpr const char *GOOD = "int f(void) { return 1; }\n";
constexpr const char *BAD = "int f(void) { return undeclared_symbol; }\n";

std::string tiny_program(std::string_view name) {
  return fmt::format("int {}(void) {{ return 1; }}\n", name);
}
}  // namespace

class XdpCompilerTest : public ::testing::Test {
 protected:
  // One cache directory per test and per process: two suites on one machine,
  // or a parallel ctest, must not share one. The environment variable is put
  // back afterwards so the setting does not leak into later tests.
  std::filesystem::path m_cache = std::filesystem::temp_directory_path()
      / fmt::format("commpass-xdp-cache-{}-{}", getpid(),
                    ::testing::UnitTest::GetInstance()->current_test_info()->name());
  std::optional<std::string> m_previous;

  void SetUp() override {
    if (!have_clang()) {
      GTEST_SKIP() << "clang not installed";
    }

    if (const char *environment = std::getenv("COMMPASS_XDP_CACHE")) {
      m_previous = environment;
    }
    std::filesystem::remove_all(m_cache);
    setenv("COMMPASS_XDP_CACHE", m_cache.c_str(), 1);
  }

  void TearDown() override {
    std::filesystem::remove_all(m_cache);
    if (m_previous) {
      setenv("COMMPASS_XDP_CACHE", m_previous->c_str(), 1);
    } else {
      unsetenv("COMMPASS_XDP_CACHE");
    }
  }

  /** The cached objects: the `.o` files of the cache (a rejected source is kept under `rejected/`, not an object). */
  [[nodiscard]] long entries() const {
    if (!std::filesystem::exists(m_cache)) {
      return 0;
    }

    long objects = 0;
    for (const auto &entry : std::filesystem::directory_iterator(m_cache)) {
      if (entry.path().extension() == ".o") {
        ++objects;
      }
    }
    return objects;
  }
};

TEST_F(XdpCompilerTest, CompilesToAnObject) {
  const auto object = xdp::Compiler::compile(GOOD);
  ASSERT_GT(object.size(), 4U);
  EXPECT_EQ(object[0], 0x7f);  // ELF magic
  EXPECT_EQ(object[1], 'E');
}

TEST_F(XdpCompilerTest, ARejectedProgramCarriesTheDiagnostic) {
  try {
    xdp::Compiler::compile(BAD);
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_COMPILE);
    EXPECT_NE(std::string(error.what()).find("undeclared_symbol"), std::string::npos) << error.what();
  }
}

// A rejected program is kept beside the cache and the message says where.
TEST_F(XdpCompilerTest, ARejectedProgramIsKeptAndNamed) {
  try {
    xdp::Compiler::compile(BAD);
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    const std::string what = error.what();
    const auto position = what.rfind("kept at ");
    ASSERT_NE(position, std::string::npos) << what;

    const std::filesystem::path kept = what.substr(position + std::string("kept at ").size());
    std::ifstream file(kept);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_EQ(text, BAD);
  }
}

// The filesystem's refusals on the rejected path are xdp-compile errors that still carry clang's diagnostic. They
// are never a bare std::filesystem_error out of a registration.
TEST_F(XdpCompilerTest, ARejectedDirectoryThatCannotBeMadeIsAnXdpCompileError) {
  std::filesystem::create_directories(m_cache);
  {
    std::ofstream file(m_cache / "rejected");  // a file where the directory of the kept sources goes
    file << "not a directory\n";
  }

  try {
    xdp::Compiler::compile(BAD);
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_COMPILE);
    const std::string what = error.what();
    EXPECT_NE(what.find("undeclared_symbol"), std::string::npos) << what;
    EXPECT_NE(what.find("could not be kept at"), std::string::npos) << what;
  }
}

// The same for the source the compiler writes before it runs clang: a cache directory it cannot write into.
TEST_F(XdpCompilerTest, ASourceThatCannotBeWrittenIsAnXdpCompileError) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root writes into a read-only directory";
  }

  std::filesystem::create_directories(m_cache);
  std::filesystem::permissions(m_cache, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
  try {
    xdp::Compiler::compile(GOOD);
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_COMPILE);
    EXPECT_NE(std::string(error.what()).find("cannot be written to"), std::string::npos) << error.what();
  }

  std::filesystem::permissions(m_cache, std::filesystem::perms::owner_all);  // TearDown removes the directory
}

TEST_F(XdpCompilerTest, ASecondCompileIsServedFromTheCache) {
  const auto first = xdp::Compiler::compile(GOOD);
  EXPECT_EQ(entries(), 1);
  const auto second = xdp::Compiler::compile(GOOD);
  EXPECT_EQ(first, second);
  EXPECT_EQ(entries(), 1);
}

TEST_F(XdpCompilerTest, FailedCompileIsNotCached) {
  EXPECT_THROW(xdp::Compiler::compile(BAD), EnvironmentError);
  EXPECT_EQ(entries(), 0);
  EXPECT_THROW(xdp::Compiler::compile(BAD), EnvironmentError);  // still rejected
}

TEST_F(XdpCompilerTest, ConcurrentCompilesOfOneSourceBothSucceed) {
  // Two compiles of the same unseen source at once: two threads here, two
  // processes on one host in the field. Both must get an object and the cache
  // must end with exactly one entry. Shared temporary names would make one of
  // them read a half-written object or fail on a vanished source file.
  std::vector<std::uint8_t> first;
  std::vector<std::uint8_t> second;
  std::exception_ptr first_error;
  std::exception_ptr second_error;

  std::thread first_thread([&] {
    try {
      first = xdp::Compiler::compile(GOOD);
    } catch (...) {
      first_error = std::current_exception();
    }
  });
  std::thread second_thread([&] {
    try {
      second = xdp::Compiler::compile(GOOD);
    } catch (...) {
      second_error = std::current_exception();
    }
  });

  first_thread.join();
  second_thread.join();
  if (first_error) {
    std::rethrow_exception(first_error);
  }
  if (second_error) {
    std::rethrow_exception(second_error);
  }

  // Both are complete objects. The debug info embeds the temporary source
  // name, so the bytes may differ; the ELF is what matters. The cache holds
  // one entry, whoever wrote it last.
  ASSERT_GT(first.size(), 4U);
  ASSERT_GT(second.size(), 4U);
  EXPECT_EQ(first[0], 0x7f);
  EXPECT_EQ(second[0], 0x7f);
  EXPECT_EQ(first[1], 'E');
  EXPECT_EQ(second[1], 'E');
  EXPECT_EQ(entries(), 1);
}

namespace {
void on_alarm(int /*unused*/) {}
}  // namespace

TEST_F(XdpCompilerTest, AnInterruptedWaitDoesNotCacheAHalfWrittenObject) {
  // A signal without SA_RESTART interrupts waitpid with EINTR while clang is
  // still writing. An unchecked waitpid would then read "success" into a
  // zeroed status and cache whatever is on disk. The wait must retry.
  struct sigaction action{};
  action.sa_handler = on_alarm;
  sigemptyset(&action.sa_mask);
  action.sa_flags = 0;  // no SA_RESTART on purpose
  struct sigaction old{};
  ASSERT_EQ(sigaction(SIGALRM, &action, &old), 0);

  struct itimerval timer{};
  timer.it_interval.tv_usec = 1000;
  timer.it_value.tv_usec = 1000;
  ASSERT_EQ(setitimer(ITIMER_REAL, &timer, nullptr), 0);

  std::vector<std::uint8_t> object;
  std::exception_ptr error;
  try {
    object = xdp::Compiler::compile(GOOD);
  } catch (...) {
    error = std::current_exception();
  }

  const struct itimerval off{};
  setitimer(ITIMER_REAL, &off, nullptr);
  sigaction(SIGALRM, &old, nullptr);
  if (error) {
    std::rethrow_exception(error);
  }

  ASSERT_GT(object.size(), 4U);
  EXPECT_EQ(object[0], 0x7f);
  EXPECT_EQ(object[1], 'E');
  EXPECT_EQ(entries(), 1);
}

// The store is keyed by the routine's source and the compile flags, never by the clang version. So an object placed
// there by any node's clang serves a hit without a compiler. A miss on a node without clang throws `ConfigError`
// (`compiler-missing`), and the message names clang, the store and the routine's user-space twin.
TEST_F(XdpCompilerTest, TheStoreKeyIsTheSourceAndTheCompilersFlagsNotItsVersion) {
  // A flag change must not keep serving objects built with the old flags. A clang upgrade keeps the node's store:
  // the object is the same program as the verifier sees it.
  const std::string source = tiny_program("keyed");
  EXPECT_EQ(xdp::Compiler::key_of(source),
            xdp::Compiler::fingerprint(source + "\n" + std::string(xdp::Compiler::compile_flags())));
  EXPECT_NE(xdp::Compiler::key_of(source), xdp::Compiler::key_of(tiny_program("other")));
  EXPECT_NE(std::string(xdp::Compiler::compile_flags()).find("-target bpf"), std::string::npos);

  (void) xdp::Compiler::compile(source);
  EXPECT_TRUE(std::filesystem::exists(m_cache / fmt::format("{:016x}.o", xdp::Compiler::key_of(source))))
      << "the object's name is the key";
}

TEST_F(XdpCompilerTest, AHitInTheStoreNeedsNoClang) {
  const std::string source = tiny_program("hit");
  const auto object =
      xdp::Compiler::compile(tiny_program("other"));  // any object's bytes, placed under the source's key by hand

  std::filesystem::create_directories(m_cache);
  {
    std::ofstream out(m_cache / fmt::format("{:016x}.o", xdp::Compiler::key_of(source)), std::ios::binary);
    out.write(reinterpret_cast<const char *>(object.data()), static_cast<std::streamsize>(object.size()));
  }

  const test_support::PathWithoutClang guard;
  EXPECT_EQ(xdp::Compiler::compile(source), object) << "the store alone serves a hit: no clang";
}

TEST_F(XdpCompilerTest, AMissWithoutClangIsRefusedByCode) {
  const test_support::PathWithoutClang guard;
  try {
    (void) xdp::Compiler::compile(tiny_program("miss"));
    FAIL() << "compiled without clang";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::COMPILER_MISSING);
    const std::string what = error.what();
    EXPECT_NE(what.find(xdp::Compiler::cache_dir().string()), std::string::npos) << what;
    EXPECT_NE(what.find("clang"), std::string::npos) << what;
    EXPECT_NE(what.find("twin"), std::string::npos) << what;

    // The source carries this node's port, position and peers, so no other node's store serves it. The refusal
    // keeps the source and names it, for a compile elsewhere.
    const auto kept = m_cache / "missing" / fmt::format("{:016x}.c", xdp::Compiler::key_of(tiny_program("miss")));
    EXPECT_NE(what.find(kept.string()), std::string::npos) << what;
    std::ifstream file(kept);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_EQ(text, tiny_program("miss")) << "the source to compile elsewhere";
    EXPECT_NE(what.find(fmt::format("{:016x}.o", xdp::Compiler::key_of(tiny_program("miss")))), std::string::npos)
        << "the object's name to place: " << what;
  }
}

// An object in the store that is not an ELF (a copy gone wrong) is not served.
TEST_F(XdpCompilerTest, AnObjectThatIsNotAnElfIsRecompiled) {
  const std::string source = tiny_program("corrupt");
  std::filesystem::create_directories(m_cache);
  const auto object = m_cache / fmt::format("{:016x}.o", xdp::Compiler::key_of(source));
  {
    const std::ofstream out(object, std::ios::binary);
  }  // empty

  const auto bytes = xdp::Compiler::compile(source);
  ASSERT_GT(bytes.size(), 4U);
  EXPECT_EQ(bytes[0], 0x7f) << "recompiled, not served empty";
  EXPECT_GT(std::filesystem::file_size(object), 4U) << "the store's copy replaced";
}

TEST_F(XdpCompilerTest, AnObjectThatIsNotAnElfWithoutClangIsRefusedNamingIt) {
  const std::string source = tiny_program("corrupt2");
  std::filesystem::create_directories(m_cache);
  const auto object = m_cache / fmt::format("{:016x}.o", xdp::Compiler::key_of(source));
  {
    std::ofstream out(object, std::ios::binary);
    out << "not an ELF";
  }

  const test_support::PathWithoutClang guard;
  try {
    (void) xdp::Compiler::compile(source);
    FAIL() << "served a non-ELF";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::COMPILER_MISSING);
    EXPECT_NE(std::string(error.what()).find(object.string()), std::string::npos) << error.what();
    EXPECT_NE(std::string(error.what()).find("not an ELF"), std::string::npos) << error.what();
  }
}

TEST_F(XdpCompilerTest, AStoreThatCannotBeSearchedIsAnXdpCompileError) {
  if (geteuid() == 0) {
    GTEST_SKIP() << "root searches any directory";
  }

  std::filesystem::create_directories(m_cache);
  std::filesystem::permissions(m_cache, std::filesystem::perms::none);
  try {
    (void) xdp::Compiler::compile(tiny_program("unsearchable"));
    FAIL() << "expected EnvironmentError";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::XDP_COMPILE);
    EXPECT_NE(std::string(error.what()).find("cannot be searched"), std::string::npos) << error.what();
  }

  std::filesystem::permissions(m_cache, std::filesystem::perms::owner_all);
}
