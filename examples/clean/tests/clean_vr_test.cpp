// The clean VR program (examples/clean/c_vr.h) over the loopback: three replicas and one client node in one process,
// stepped in turn by this thread. It runs the normal case on the library's routines: a request commits on the keyed
// quorum of PREPARE_OKs and the client's closed loop completes. The protocol's cases are left to the cores' tests.
#include "c_vr.h"
#include "commpass.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
constexpr std::uint16_t BASE_PORT = 13761;

struct Rig {
  cvr::Config config;
  std::vector<std::unique_ptr<Commpass>> instances;  // r0, r1, r2, c0
  std::vector<std::unique_ptr<cvr::Replica>> replicas;
  std::unique_ptr<cvr::ClientNode> client;

  explicit Rig(std::uint64_t requests, std::uint32_t load) {
    for (std::uint16_t index = 0; index < 4; ++index) {
      config.peers.emplace_back(index < 3 ? "r" + std::to_string(index) : "c0",
                                "127.0.0.1:" + std::to_string(BASE_PORT + index));
    }
    config.requests = requests;
    config.load = load;
    config.retransmit = 50ms;
    config.replicas = 3;

    // Discovery meets every peer at once: the inits run on a thread each.
    std::vector<std::future<Commpass>> inits;
    inits.reserve(4);
    for (std::uint16_t index = 0; index < 4; ++index) {
      inits.push_back(std::async(std::launch::async, [this, index] {
        return Commpass::init("lo", config.peers,
                              Commpass::Options{.backend = backends::Kind::UDP,
                                                .port = static_cast<std::uint16_t>(BASE_PORT + index),
                                                .bootstrap_timeout = 10s});
      }));
    }
    for (auto &init : inits) {
      instances.push_back(std::make_unique<Commpass>(init.get()));
    }

    for (std::size_t index = 0; index < 3; ++index) {
      replicas.push_back(std::make_unique<cvr::Replica>(*instances[index], config, index));
    }
    client = std::make_unique<cvr::ClientNode>(*instances[3], config, 0);
  }

  /**
   * Steps every instance and scans the client's retransmissions, while `done` does not hold and `budget` has not
   * elapsed. A `done` that never holds steps for the whole budget.
   * \return whether `done` held
   */
  bool run_until(const std::function<bool()> &done, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
      for (auto &instance : instances) {
        (void) instance->step(1ms);
      }
      client->scan_retransmissions();
      if (done()) {
        return true;
      }
    }
    return done();
  }
};
}  // namespace

TEST(CleanVr, ARequestCommitsOnThePrepareOkQuorumAndTheClientsLoopCompletes) {
  Rig rig(20, 2);
  rig.client->begin();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->completed() == 20; }, 5000ms))
      << "completed " << rig.client->completed();
  EXPECT_EQ(rig.replicas[0]->commit_number(), 20U) << "the primary committed every op";
  EXPECT_GE(rig.replicas[1]->commit_number() + rig.replicas[2]->commit_number(), 20U)
      << "the backups learned the commit point";
  EXPECT_EQ(rig.replicas[0]->applied(), 20U);
}

TEST(CleanVr, ARetransmittedRequestIsAnsweredFromTheClientTableNotExecutedTwice) {
  Rig rig(5, 1);
  rig.client->begin();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->completed() == 5; }, 5000ms));
  const std::uint64_t ops = rig.replicas[0]->op_number();

  cvr::VrMessage again{};
  again.type = cvr::MsgType::REQ;
  again.client_id = 0;
  again.req_number = 5;  // the last request, sent once more
  rig.instances[3]->backend().send(rig.instances[3]->cluster().position("r0"), again);
  (void) rig.run_until([] { return false; }, 200ms);

  EXPECT_EQ(rig.replicas[0]->op_number(), ops) << "a replayed request opened a new op";
  EXPECT_EQ(rig.replicas[0]->applied(), 5U);
}
