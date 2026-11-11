#include "abd_mode.h"
#include "args.h"
#include "command_line.h"
#include "fatal.h"
#include "utils/error.h"

#include <array>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace examples;

// The command-line words every multi-node example shares. The peers are words of the command line, not compiled
// in, so a demo runs on any cluster.
TEST(DemoArgs, PeersAreNameEqualsIpWithAnOptionalPort) {
  const test_support::CommandLine words{"a=10.0.0.1", "b=10.0.0.2:13301"};
  const auto peers = args::parse_peers(words.words(), 2);
  ASSERT_EQ(peers.size(), 2U);
  EXPECT_EQ(peers[0], (std::pair<std::string, std::string>{"a", "10.0.0.1"}));
  EXPECT_EQ(peers[1].second, "10.0.0.2:13301");
}

TEST(DemoArgs, TooFewPeersIsRefused) {
  // A demo given fewer peers than its topology needs must end with the usage, not hang in discovery waiting for
  // nobody.
  const test_support::CommandLine words{"a=10.0.0.1"};
  EXPECT_THROW(args::parse_peers(words.words(), 2), args::Usage);
}

TEST(DemoArgs, AWordWithoutEqualsIsRefused) {
  const test_support::CommandLine words{"a=10.0.0.1", "eth1"};
  EXPECT_THROW(args::parse_peers(words.words(), 1), args::Usage);
}

TEST(DemoArgs, BackendNamesAndAuto) {
  EXPECT_EQ(args::parse_backend("rdma"), commpass::backends::Kind::RDMA);
  EXPECT_EQ(args::parse_backend("afxdp"), commpass::backends::Kind::AFXDP)
      << "the word's spelling, the table's name AF_XDP";
  EXPECT_EQ(args::parse_backend("udp"), commpass::backends::Kind::UDP);
  EXPECT_EQ(args::parse_backend("auto"), std::nullopt);
  EXPECT_THROW(args::parse_backend("tcp"), args::Usage);
}

// The backend word goes through the process table, so a name nothing registered throws `Usage`, and the message
// lists the registered names. `tcp` always throws. `io_uring` is a word once the examples have registered the plug-in
// (before main, below). In a tree built without liburing it throws too, and the message names the shipped three.
namespace {
const bool EXAMPLE_BACKENDS_REGISTERED = [] {
  args::register_example_backends();
  args::register_example_backends();  // idempotent
  return true;
}();
}  // namespace

TEST(DemoArgs, AnUnregisteredBackendNameListsTheRegisteredOnes) {
  EXPECT_TRUE(EXAMPLE_BACKENDS_REGISTERED);
  try {
    (void) args::parse_backend("tcp");
    FAIL() << "nothing registers TCP";
  } catch (const args::Usage &error) {
    const std::string what = error.what();
    EXPECT_NE(what.find("auto|rdma|afxdp|udp"), std::string::npos) << what << " (the table's order)";
    EXPECT_NE(what.find("tcp"), std::string::npos) << what;
  }
#if COMMPASS_IO_URING
  EXPECT_EQ(args::parse_backend("io_uring"), commpass::backends::Kind("IO_URING"))
      << "the plug-in's word, registered by register_example_backends()";
  EXPECT_NE(args::backend_words().find("|io_uring"), std::string::npos) << args::backend_words();
#else
  EXPECT_THROW((void) args::parse_backend("io_uring"), args::Usage) << "built without liburing";
#endif
}

TEST(DemoArgs, IsolationLevels) {
  EXPECT_EQ(args::parse_isolation("none"), commpass::system::IsolationLevel::NONE);
  EXPECT_EQ(args::parse_isolation("balanced"), commpass::system::IsolationLevel::BALANCED);
  EXPECT_EQ(args::parse_isolation("high"), commpass::system::IsolationLevel::HIGH_PERFORMANCE);
  EXPECT_THROW(args::parse_isolation("max"), args::Usage);
}

TEST(DemoArgs, IndexOfTheLocalName) {
  const commpass::Commpass::RemoteNodesList peers{{"a", "1"}, {"b", "2"}};
  EXPECT_EQ(args::index_of(peers, "b"), 1U);
  EXPECT_THROW(args::index_of(peers, "c"), args::Usage);
}

// A list names cores or queues, so it has no negative number. A dash at the start, after a comma or after another dash
// is a sign, and the error says so. The list parser of the library reads that sign as a range with an empty end.
// Without the check, the error would ask for "a list like 1,2-3" of a word that looks like one.
TEST(DemoArgs, AListIsNumbersAndRangesWithoutASign) {
  EXPECT_EQ(args::parse_list("", "cores"), std::vector<unsigned>{});
  EXPECT_EQ(args::parse_list("1,2-3", "cores"), (std::vector<unsigned>{1, 2, 3}));
  for (const char *const word : {"-1", "1,-2", "1--3"}) {
    try {
      (void) args::parse_list(word, "FD_CORES");
      FAIL() << word << " holds a negative number";
    } catch (const args::Usage &error) {
      EXPECT_NE(std::string(error.what()).find("FD_CORES must be a list of non-negative numbers"), std::string::npos)
          << word << ": " << error.what();
    }
  }
  try {
    (void) args::parse_list("1,x", "FD_QUEUES");
    FAIL() << "x is not a number";
  } catch (const args::Usage &error) {
    EXPECT_NE(std::string(error.what()).find("FD_QUEUES must be a list like 1,2-3"), std::string::npos) << error.what();
  }
}

// A range written from its high end to its low end names nothing. The empty list means "let the library choose", so a
// word that asks for something and yields that list is refused, not read as no word at all.
TEST(DemoArgs, ARangeThatNamesNothingIsRefused) {
  for (const char *const word : {"3-1", "5-2,9-8"}) {
    try {
      (void) args::parse_list(word, "FD_CORES");
      FAIL() << word << " names no core";
    } catch (const args::Usage &error) {
      EXPECT_NE(std::string(error.what()).find("FD_CORES names nothing"), std::string::npos)
          << word << ": " << error.what();
    }
  }
  EXPECT_EQ(args::parse_list("3-3", "cores"), std::vector<unsigned>{3}) << "a range of one is a list of one";
}

// A count is decimal digits only, and any other word throws `Usage`. A bare std::stoul would wrap "-5" to 2^64-5,
// and on a word too large it would throw std::out_of_range past main. The last two cases are the lower bound a
// caller may ask for.
TEST(DemoArgs, CountsAreNonNegativeIntegers) {
  EXPECT_EQ(args::parse_count("7", "requests"), 7U);
  EXPECT_EQ(args::parse_count("0", "die_after"), 0U);
  EXPECT_THROW(args::parse_count("-5", "run_s"), args::Usage);
  EXPECT_THROW(args::parse_count("12x", "load"), args::Usage);
  EXPECT_THROW(args::parse_count("", "load"), args::Usage);
  EXPECT_THROW(args::parse_count("+7", "load"), args::Usage);
  EXPECT_THROW(args::parse_count("99999999999999999999", "requests"), args::Usage);
  EXPECT_THROW(args::parse_count("0", "run_s", 1), args::Usage);
  EXPECT_EQ(args::parse_count("1", "run_s", 1), 1U);
}

// A number is the whole word or a usage error. `std::stod` reads "1.5ms" as 1.5 and throws `std::invalid_argument`
// on "abc", which a `main` that catches `Usage` would let through as an abort.
TEST(DemoArgs, ANumberIsTheWholeWord) {
  EXPECT_DOUBLE_EQ(args::parse_number<double>("0.5", "hb_ms"), 0.5);
  EXPECT_DOUBLE_EQ(args::parse_number<double>("10", "hb_ms"), 10.0);
  EXPECT_DOUBLE_EQ(args::parse_number<double>("-2.5", "hb_ms"), -2.5) << "the caller checks the sign";
  EXPECT_EQ(args::parse_number<long long>("250", "hb_us"), 250);
  EXPECT_EQ(args::parse_number<long long>("-5", "hb_us"), -5) << "the caller checks the sign";
  for (const char *const word : {"abc", "", "1.5ms", " 1", "nan", "inf", "1e999"}) {
    EXPECT_THROW((void) args::parse_number<double>(word, "hb_ms"), args::Usage) << word;
  }
  for (const char *const word : {"abc", "", "1.5", "12x", "99999999999999999999"}) {
    EXPECT_THROW((void) args::parse_number<long long>(word, "hb_us"), args::Usage) << word;
  }
  try {
    (void) args::parse_number<double>("abc", "hb_ms");
    FAIL() << "abc is not a number";
  } catch (const args::Usage &error) {
    EXPECT_STREQ(error.what(), "hb_ms must be a number, got: abc");
  }
}

// The <mode> word of `abd` and `abd_ycsb`: a plane, or `auto` for nothing (the register then picks its plane).
TEST(DemoArgs, TheAbdModeWordIsAPlaneOrAuto) {
  EXPECT_EQ(abd::parse_mode("message"), abd::Plane::MESSAGE);
  EXPECT_EQ(abd::parse_mode("onesided"), abd::Plane::ONE_SIDED);
  EXPECT_EQ(abd::parse_mode("auto"), std::nullopt);
  EXPECT_THROW((void) abd::parse_mode("one-sided"), args::Usage);
  EXPECT_THROW((void) abd::parse_mode(""), args::Usage);
}

// A library error ends a program with one line on the standard error and the exit code 1. The code leads the line: it
// is the part a script can match.
TEST(DemoArgs, ALibraryErrorIsOneFatalLineAndTheExitCodeOne) {
  const commpass::ConfigError error(commpass::ErrorCode::INVALID_ADDRESS, "not an address: 10.0.0");
  testing::internal::CaptureStderr();
  const int exit_code = examples::fatal(error);
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "fatal: invalid-address: not an address: 10.0.0\n");
  EXPECT_EQ(exit_code, 1);
}

// Any other exception ends the program the same way, with its message alone. The protocol cores throw
// `std::runtime_error` for a cluster they cannot serve, and a program must not end in an abort for that.
TEST(DemoArgs, AnyOtherExceptionIsOneFatalLineWithItsMessage) {
  const std::runtime_error error("ABD one-sided: value does not fit the CAS word (max 2 bytes)");
  const std::exception &as_base = error;
  testing::internal::CaptureStderr();
  const int exit_code = examples::fatal(as_base);
  EXPECT_EQ(testing::internal::GetCapturedStderr(),
            "fatal: ABD one-sided: value does not fit the CAS word (max 2 bytes)\n");
  EXPECT_EQ(exit_code, 1);
}

// A library error handed over as its base class still prints its code, so a `main` with one handler loses nothing.
TEST(DemoArgs, ALibraryErrorSeenAsItsBaseStillPrintsItsCode) {
  const commpass::LogicError error(commpass::ErrorCode::BATCH_STATE, "register batch is closed");
  const std::exception &as_base = error;
  testing::internal::CaptureStderr();
  (void) examples::fatal(as_base);
  EXPECT_EQ(testing::internal::GetCapturedStderr(), "fatal: batch-state: register batch is closed\n");
}
