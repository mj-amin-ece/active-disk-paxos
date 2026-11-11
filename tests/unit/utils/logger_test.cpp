#include "commpass.h"
#include "libbpf_print.h"
#include "utils/logger.h"

#include <bpf/libbpf.h>
#include <cstdio>
#include <gtest/gtest.h>
#include <string>
#include <thread>

using namespace commpass;

// The line a message prints: the level's coloured name in brackets, the message, a newline. The prefixes are
// formatted once, in src/utils/logger.cpp; every logging unit prints a string.
TEST(Logger, PrintsThePrefixAndTheMessageAtOrAboveTheLevel) {
  Logger &logger = Logger::get();
  const LogLevel before = logger.level();
  logger.set_level(LogLevel::INFO);

  testing::internal::CaptureStdout();
  logger.info("hello {}", 42);
  logger.debug("not printed {}", 1);
  const std::string out = testing::internal::GetCapturedStdout();
  logger.set_level(before);

  EXPECT_NE(out.find("INFO"), std::string::npos) << out;
  EXPECT_NE(out.find("] hello 42\n"), std::string::npos) << out;
  EXPECT_EQ(out.find("not printed"), std::string::npos) << out;
  EXPECT_EQ(out.front(), '[');

  EXPECT_TRUE(detail::level_prefix(LogLevel::ERROR).contains("ERROR"));
  EXPECT_NE(detail::level_prefix(LogLevel::DEBUG), detail::level_prefix(LogLevel::CRITICAL));
}

// The inits of two instances may overlap, each applying its Options::log_level, so the level is an atomic and the
// last writer wins. TSan reports a plain enum under this test.
TEST(Logger, TheLevelIsAtomicAndTheLastWriterWins) {
  const LogLevel before = Logger::get().level();
  std::thread writer([] {
    for (int i = 0; i < 2000; ++i) {
      Logger::get().set_level(i % 2 == 0 ? LogLevel::INFO : LogLevel::ERROR);
    }
  });
  std::thread reader([] {
    for (int i = 0; i < 2000; ++i) {
      (void) Logger::get().level();
    }
  });
  writer.join();
  reader.join();

  Logger::get().set_level(LogLevel::WARNING);
  EXPECT_EQ(Logger::get().level(), LogLevel::WARNING);
  Logger::get().set_level(before);
}

// libbpf's output goes to the logger at DEBUG instead of being discarded: a rejected XDP program then shows the
// verifier's words. The callback is the one Commpass::init installs, read back through libbpf_set_print, which
// returns the previous callback.
TEST(Logger, LibbpfOutputReachesTheLoggerAtDebug) {
  Logger &logger = Logger::get();
  const LogLevel before = logger.level();
  const auto instance = Commpass::init("lo");  // global_setup installs the callback
  libbpf_print_fn_t installed = libbpf_set_print(nullptr);
  libbpf_set_print(installed);
  ASSERT_NE(installed, nullptr) << "init left libbpf's default printer in place (or none)";

  logger.set_level(LogLevel::DEBUG);
  testing::internal::CaptureStdout();
  (void) test_support::call_libbpf_print(installed, LIBBPF_WARN, "libbpf: verifier: %s %d\n", "r0", 7);
  const std::string out = testing::internal::GetCapturedStdout();
  logger.set_level(before);

  EXPECT_NE(out.find("libbpf: verifier: r0 7"), std::string::npos) << out;
  EXPECT_NE(out.find("DEBUG"), std::string::npos) << out;
  EXPECT_EQ(out.find("\n\n"), std::string::npos) << "libbpf's trailing newline is not doubled: " << out;
}

TEST(Logger, InitLeavesStdoutsBufferingAlone) {
  // stdout is line-buffered before init, as a terminal gives it to a program, and must still be so after. The
  // examples ask for the buffering they want.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  const auto instance = Commpass::init("lo");

  // A buffered stdout holds a partial line; an unbuffered one would have written it. gtest's capture reads the
  // descriptor through a temporary file.
  testing::internal::CaptureStdout();
  ASSERT_GE(std::fputs("partial", stdout), 0);
  const std::string captured_so_far = testing::internal::GetCapturedStdout();

  // With buffering intact, GetCapturedStdout flushes the pending bytes itself. With setvbuf(_IONBF) the bytes are
  // written at fputs. Both give "partial", so the buffer mode is what tells them apart.
  EXPECT_EQ(captured_so_far, "partial");
  // glibc keeps the mode in the flags of the FILE: _IO_UNBUFFERED is the _IONBF bit. It is the only libc this tree
  // builds against.
  EXPECT_FALSE(stdout->_flags & _IONBF) << "init set stdout unbuffered";
}

// One default in every build; `Commpass::init` applies `Options::log_level` on top.
TEST(Logger, TheDefaultLevelIsWarningInEveryBuild) {
  EXPECT_EQ(commpass::Logger::DEFAULT_LEVEL, commpass::LogLevel::WARNING);
}
