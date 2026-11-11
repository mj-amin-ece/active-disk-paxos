#include "command_line.h"
#include "fd_core.h"

#include <gtest/gtest.h>
#include <initializer_list>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

// The variant table of `fd`: the paper's twenty detector programs and four register-plane rows, each a distinct flag
// set, each reproducing its own record shapes.
namespace {
/**
 * The shape of a record line: its prefix and its keys in order (records.md). The stream extractions read the prefix
 * first, then one `key=value` word at a time.
 */
std::string shape(const std::string &line) {
  std::istringstream stream(line);
  std::string word;
  std::string out;
  stream >> out;
  while (stream >> word) {
    out += " " + word.substr(0, word.find('=') + 1);
  }
  return out;
}
}  // namespace

TEST(FdVariantTable, EveryRowHasADistinctFlagSetAndProgramName) {
  std::set<std::string> flags;
  std::set<std::string> names;
  std::set<std::string> tokens;
  for (const auto &variant : fd::VARIANTS) {
    flags.insert(fd::flag_string(variant.flags));
    names.insert(std::string(variant.program));
    tokens.insert(std::string(variant.token));
  }

  // The paper's twenty programs, and the four rows of the register plane.
  EXPECT_EQ(fd::VARIANTS.size(), 24U);
  EXPECT_EQ(flags.size(), 24U) << "two rows share a flag set";
  EXPECT_EQ(names.size(), 24U);
  EXPECT_EQ(tokens.size(), 24U);
}

// The register plane is the paper's "stores it in a register ... a local or a remote register read". Its four rows
// resolve by their flag sets, with the rule and the shape of the pull detector.
TEST(FdVariantTable, TheRegisterPlaneRowsResolve) {
  using namespace fd;
  const auto *ring =
      lookup({Topology::RING, Plane::REGISTER, Detect::READ_TWICE, false, Sender::SINGLE, Notify::MULTICAST, false});
  ASSERT_NE(ring, nullptr);
  EXPECT_EQ(ring->token, "reg");
  EXPECT_EQ(ring->program, "ukharon_reg");
  EXPECT_EQ(ring->suspect, SuspectShape::PULL);

  const auto *all_probe =
      lookup({Topology::ALL, Plane::REGISTER, Detect::READ_TWICE, true, Sender::SINGLE, Notify::UNICAST, false});
  ASSERT_NE(all_probe, nullptr);
  EXPECT_EQ(all_probe->token, "fp_fide_reg");
  EXPECT_EQ(lookup({Topology::RING, Plane::REGISTER, Detect::READ_TWICE, true, Sender::SINGLE, Notify::UNICAST, false})
                ->token,
            "fp_reg");
  EXPECT_EQ(
      lookup({Topology::ALL, Plane::REGISTER, Detect::READ_TWICE, false, Sender::SINGLE, Notify::MULTICAST, false})
          ->token,
      "fide_reg");

  // The ring row again, from its command line.
  std::size_t first = 0;
  const test_support::CommandLine arguments(
      {"--topology", "ring", "--plane", "register", "--detect", "read-twice", "x"});
  EXPECT_EQ(lookup(parse_flags(arguments.words(), first))->program, "ukharon_reg");
  EXPECT_EQ(first, 6U);
  EXPECT_EQ(name_of(Plane::REGISTER), "register");
}

TEST(FdVariantTable, LookupRoundTripsEveryRow) {
  for (const auto &variant : fd::VARIANTS) {
    const auto *found = fd::lookup(variant.flags);
    ASSERT_NE(found, nullptr) << variant.program;
    EXPECT_EQ(found->program, variant.program);
    EXPECT_EQ(fd::lookup_program(variant.program), &variant);
  }
  EXPECT_EQ(fd::lookup_program("nobody"), nullptr);
}

TEST(FdVariantTable, TheSpecsNamedSetsResolve) {
  std::size_t first = 0;
  auto arguments = test_support::CommandLine(
      {"--topology", "ring", "--plane", "send", "--detect", "deadline", "--sender", "single", "x"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "ukharon_st");
  EXPECT_EQ(first, 8U);

  arguments = test_support::CommandLine(
      {"--topology", "ring", "--plane", "send", "--detect", "lib-timeout", "--sender", "threads"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "ukharon_timeout");
  arguments = test_support::CommandLine({"--topology", "all", "--plane", "send", "--detect", "deadline"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "fide");
  arguments = test_support::CommandLine({"--topology", "all", "--plane", "mcast", "--detect", "deadline", "--probe"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "fide_mcast_fp");
  arguments = test_support::CommandLine(
      {"--topology", "ring", "--plane", "write", "--detect", "deadline"});  // notify derived: mcast
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "ukharon_passive");
  arguments = test_support::CommandLine(
      {"--topology", "all", "--plane", "xdp", "--hb-send", "mcast", "--detect", "freeze", "--probe"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first))->program, "fide_pure_fp");
}

TEST(FdVariantTable, UnknownCombinationIsRefusedByName) {
  // A flag set no row has must not run a half-configured detector. `lookup` returns null for it, and the program
  // throws `std::invalid_argument` on the null.
  std::size_t first = 0;
  const test_support::CommandLine arguments({"--topology", "ring", "--plane", "write", "--detect", "lib-timeout"});
  EXPECT_EQ(fd::lookup(fd::parse_flags(arguments.words(), first)), nullptr);

  // A word outside the grammar, or a required flag left out, never reaches the table: `parse_flags` throws.
  const test_support::CommandLine bad({"--topology", "star"});
  EXPECT_THROW(fd::parse_flags(bad.words(), first), std::invalid_argument);
  const test_support::CommandLine missing({"--topology", "ring"});
  EXPECT_THROW(fd::parse_flags(missing.words(), first), std::invalid_argument);  // --plane and --detect are required
  const test_support::CommandLine unknown({"--topology", "ring", "--plane", "send", "--detect", "freeze", "--fast"});
  EXPECT_THROW(fd::parse_flags(unknown.words(), first), std::invalid_argument);
}

TEST(FdRecordShapes, ConfigOperationalAndProbe) {
  const fd::ConfigFields fields{.node = "node1",
                                .index = 0,
                                .n = 3,
                                .heartbeat_argument = "100",
                                .window_argument = "250",
                                .links = 1,
                                .isolation = "none",
                                .backend = "UDP",
                                .t_real_ns = 1,
                                .t_steady_ns = 2};

  EXPECT_EQ(shape(fd::config_line(*fd::lookup_program("ukharon"), fields)),
            "FD-CONFIG node= index= n= variant= hb_ms= check_ms= isolation= backend= t_real_ns= t_steady_ns=");
  EXPECT_EQ(shape(fd::config_line(*fd::lookup_program("ukharon_fp"), fields)),
            "FD-CONFIG node= index= n= variant= hb_us= check_us= isolation= backend= t_steady_ns=");
  EXPECT_EQ(shape(fd::config_line(*fd::lookup_program("fide_mcast_fp"), fields)),
            "FD-CONFIG node= index= n= variant= hb_us= timeout_us= links= isolation= backend= t_steady_ns=");
  EXPECT_EQ(shape(fd::config_line(*fd::lookup_program("fide_passive_fp"), fields)),
            "FD-CONFIG node= index= n= variant= hb_us= check_us= isolation= backend= t_steady_ns=");
  EXPECT_EQ(shape(fd::config_line(*fd::lookup_program("ukharon_timeout"), fields)),
            "FD-CONFIG node= index= n= variant= hb_ms= check_ms= isolation= backend= t_real_ns= t_steady_ns=");
  EXPECT_NE(fd::config_line(*fd::lookup_program("ukharon"), fields).find("variant=poll hb_ms=100 check_ms=250"),
            std::string::npos);
}

TEST(FdRecordShapes, SuspectShapesMatchTheirProgram) {
  const fd::SuspectFields fields{.predecessor = 2,
                                 .name = "node3",
                                 .t_real_ns = 1,
                                 .t_steady_ns = 2,
                                 .last_heartbeat_real_ns = 3,
                                 .last_heartbeat_steady_ns = 4,
                                 .predecessor_heartbeat = 5,
                                 .read_error = true};

  EXPECT_EQ(shape(fd::suspect_line(*fd::lookup_program("ukharon"), fields)),
            "FD-SUSPECT pred= name= t_real_ns= t_steady_ns= last_hb_real_ns= last_hb_steady_ns= pred_hb=");
  EXPECT_EQ(shape(fd::suspect_line(*fd::lookup_program("ukharon_st"), fields)),
            "FD-SUSPECT pred= name= t_real_ns= t_steady_ns= last_hb_steady_ns= pred_hb=");
  EXPECT_EQ(shape(fd::suspect_line(*fd::lookup_program("fide"), fields)),
            "FD-SUSPECT pred= name= t_real_ns= t_steady_ns= last_hb_steady_ns=");
  EXPECT_EQ(shape(fd::suspect_line(*fd::lookup_program("ukharon_pull"), fields)),
            "FD-SUSPECT pred= name= t_real_ns= t_steady_ns= last_hb_steady_ns= pred_hb= read_error=");

  // Without a read error the pull line has no `read_error` key.
  const fd::SuspectFields clean{.predecessor = 2,
                                .name = "node3",
                                .t_real_ns = 1,
                                .t_steady_ns = 2,
                                .last_heartbeat_real_ns = 3,
                                .last_heartbeat_steady_ns = 4,
                                .predecessor_heartbeat = 5,
                                .read_error = false};
  EXPECT_EQ(shape(fd::suspect_line(*fd::lookup_program("ukharon_pull"), clean)),
            "FD-SUSPECT pred= name= t_real_ns= t_steady_ns= last_hb_steady_ns= pred_hb=");
}

TEST(FdRecordShapes, FpSummaryFollowsTheVariant) {
  const fd::SummaryFields fields{.heartbeat_argument = "1000",
                                 .window_argument = "5000",
                                 .links = 2,
                                 .fp = 3,
                                 .elapsed_s = 5,
                                 .fp_per_min = 36.0};

  EXPECT_EQ(shape(fd::fp_summary_line(*fd::lookup_program("ukharon_fp"), fields)),
            "FD-FP-SUMMARY variant= hb_us= check_us= fp= elapsed_s= fp_per_min=");
  EXPECT_EQ(shape(fd::fp_summary_line(*fd::lookup_program("ukharon_fp_timeout"), fields)),
            "FD-FP-SUMMARY variant= hb_us= timeout_us= fp= elapsed_s= fp_per_min=");
  EXPECT_EQ(shape(fd::fp_summary_line(*fd::lookup_program("fide_pull_fp"), fields)),
            "FD-FP-SUMMARY variant= hb_us= check_us= links= fp= elapsed_s= fp_per_min=");
  EXPECT_EQ(shape(fd::fp_summary_line(*fd::lookup_program("fide_mcast_fp"), fields)),
            "FD-FP-SUMMARY variant= hb_us= timeout_us= links= fp= elapsed_s= fp_per_min=");
  EXPECT_NE(fd::fp_summary_line(*fd::lookup_program("fide_pull_fp"), fields)
                .find("variant=fp_fide_pull hb_us=1000 check_us=5000 links=2 fp=3"),
            std::string::npos);
}

TEST(FdRecordShapes, TheOtherLines) {
  EXPECT_EQ(shape(fd::death_planned_line(1, 2)), "FD-DEATH-PLANNED t_real_ns= t_steady_ns=");
  EXPECT_EQ(shape(fd::failure_receive_line(2, "node3", "node1", 1, 2)),
            "FD-FAILURE-RECV idx= name= from= t_real_ns= t_steady_ns=");
  EXPECT_EQ(shape(fd::probe_line("node2", -12, 900)), "FD-PROBE peer= offset_ns= rtt_ns=");
  EXPECT_EQ(shape(fd::fp_count_line(0, 5)), "FD-FP-COUNT fp= elapsed_s=");
}
