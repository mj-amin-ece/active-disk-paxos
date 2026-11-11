#include "meta/condition.h"
#include "meta/expression.h"
#include "meta/payload_tag.h"
#include "meta/receive_action.h"
#include "meta/state.h"
#include "meta/update.h"
#include "peers.h"
#include "system/cluster.h"
#include "xdp/gen/code_builder.h"
#include "xdp/programs/subprogs/quorum.h"
#include "xdp/programs/subprogs/receive.h"
#include "xdp/programs/subprogs/timeout.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <string>

using namespace commpass;

// The three kernel-side sub-programs' generated C for one fixed specification, byte for byte. The fixtures under
// golden/ hold the generators' output. A change to a generator's text, its holes or its prologue shows as a diff
// here before it reaches the compiler. COMMPASS_GOLDEN_UPDATE=1 in the environment rewrites the fixtures.
namespace {
struct Probe {
  int first;
  int second;
};

struct GoldenState : commpass::State {
  int count{};
  int flag{};
};

constexpr int STATE_FD = 7;
constexpr std::uint16_t SELF = 2;
constexpr std::uint16_t PORT = 13254;

std::filesystem::path golden_dir() {
  return std::filesystem::path(__FILE__).parent_path() / "golden";
}

std::string read_file(const std::filesystem::path &path) {
  std::ifstream stream(path);
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

/**
 * Expects `generated` to equal the fixture `name`. With COMMPASS_GOLDEN_UPDATE set it writes `generated` as the new
 * fixture instead and fails, so the run is repeated without the variable.
 */
void expect_golden(const std::string &name, const std::string &generated) {
  const std::filesystem::path path = golden_dir() / (name + ".c");
  if (std::getenv("COMMPASS_GOLDEN_UPDATE") != nullptr) {
    std::ofstream(path) << generated;
    FAIL() << "fixture written: " << path << " (re-run without COMMPASS_GOLDEN_UPDATE)";
  }
  ASSERT_TRUE(std::filesystem::exists(path)) << "no fixture at " << path << ": run once with COMMPASS_GOLDEN_UPDATE=1";
  EXPECT_EQ(generated, read_file(path)) << "the generated C of " << name << " changed; diff it against " << path;
}

struct GoldenCluster {
  system::Cluster cluster{std::string("lo")};

  GoldenCluster() {
    test_support::assign_positions(cluster, {{.name = "a", .ip = "10.0.0.1"}, {.name = "b", .ip = "10.0.0.2"}});
    cluster.add_remote(test_support::make_remote({.name = "a", .ip = "10.0.0.1"}));
    cluster.add_remote(test_support::make_remote({.name = "b", .ip = "10.0.0.2"}));
  }
};
}  // namespace

TEST(SubProgramGolden, ReceiveGeneratesTheSameSource) {
  const GoldenCluster rig;
  const auto source = xdp::Receive::generate_code(
      STATE_FD, rig.cluster.remotes(), meta::tag_of<Probe>(), sizeof(Probe), sizeof(GoldenState),
      meta::Condition("{} == 3", &Probe::first),
      meta::Updates{U("{} = 100", &Probe::second), U("{} = {} + 1", &GoldenState::count, &GoldenState::count)},
      meta::ReceiveAction::PASS, SELF, PORT);
  expect_golden("receive", source.build());
}

TEST(SubProgramGolden, TimeoutGeneratesTheSameSource) {
  const GoldenCluster rig;
  const auto source = xdp::Timeout::generate_code(
      STATE_FD, rig.cluster.remotes(), meta::tag_of<Probe>(), 1'000'000ULL, sizeof(Probe), sizeof(GoldenState),
      meta::Condition("{} == 3", &Probe::first), meta::Updates{U("{} = 1", &GoldenState::flag)},
      meta::Updates{U("{} = 0", &GoldenState::flag)}, meta::ReceiveAction::PASS, SELF, PORT, true);
  expect_golden("timeout", source.build());
}

TEST(SubProgramGolden, QuorumGeneratesTheSameSource) {
  GoldenCluster rig;
  const auto source = xdp::Quorum::generate_code(STATE_FD, rig.cluster, meta::tag_of<Probe>(), 2, sizeof(Probe),
                                                 sizeof(GoldenState), meta::Condition("{} == 3", &Probe::first),
                                                 meta::Updates{U("{} = 100", &Probe::second)},
                                                 meta::Expression("{}", &Probe::first), 2);
  expect_golden("quorum", source.build());
}

// The same specifications with the echo (RETX): the receive and timeout generators' address swap and their verdict.
TEST(SubProgramGolden, ReceiveWithRetxGeneratesTheSameSource) {
  const GoldenCluster rig;
  const auto source =
      xdp::Receive::generate_code(STATE_FD, rig.cluster.remotes(), meta::tag_of<Probe>(), sizeof(Probe),
                                  sizeof(GoldenState), meta::Condition("{} == 3", &Probe::first),
                                  meta::Updates{U("{} = 100", &Probe::second)}, meta::ReceiveAction::RETX, SELF, PORT);
  expect_golden("receive_retx", source.build());
}

TEST(SubProgramGolden, TimeoutWithRetxGeneratesTheSameSource) {
  const GoldenCluster rig;
  const auto source = xdp::Timeout::generate_code(
      STATE_FD, rig.cluster.remotes(), meta::tag_of<Probe>(), 1'000'000ULL, sizeof(Probe), sizeof(GoldenState),
      meta::Condition("{} == 3", &Probe::first), meta::Updates{U("{} = 1", &GoldenState::flag)},
      meta::Updates{U("{} = 0", &GoldenState::flag)}, meta::ReceiveAction::RETX, SELF, PORT, true);
  expect_golden("timeout_retx", source.build());
}
