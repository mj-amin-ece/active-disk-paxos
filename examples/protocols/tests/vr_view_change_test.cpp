#include "vr_replica.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <vector>

using namespace commpass;
using namespace std::chrono_literals;

// VR's view change over the loopback in one process: three replicas and one client node on four ports, every
// instance stepped in turn by this thread. The primary dies by being stepped no more. The view timer is 200 ms here
// (the binary's default is 2 s).
namespace {
constexpr std::uint16_t BASE_PORT = 13701;

struct Rig {
  vr::Config config;
  std::deque<vr::Config> replica_configs;            // one per replica: a test may give a replica its own view timeout
  std::vector<std::unique_ptr<Commpass>> instances;  // r0 .. r(n-1), c0
  std::vector<std::unique_ptr<vr::Replica>> replicas;
  std::unique_ptr<vr::ClientNode> client;
  std::vector<bool> live;

  explicit Rig(std::uint64_t requests = 50, std::uint32_t load = 2, std::size_t replica_count = 3,
               std::vector<std::chrono::milliseconds> timeouts = {}, vr::Flags flags = {}) {
    config.iface = "lo";
    config.flags = flags;
    config.backend = backends::Kind::UDP;
    const auto nodes = static_cast<std::uint16_t>(replica_count + 1);
    for (std::uint16_t index = 0; index < nodes; ++index) {
      config.peers.emplace_back(index < replica_count ? "r" + std::to_string(index) : "c0",
                                "127.0.0.1:" + std::to_string(BASE_PORT + index));
    }
    config.requests = requests;
    config.load = load;
    config.retransmit_ms = 50;
    config.replicas = replica_count;
    config.n_clients = 1;
    config.min_votes = static_cast<unsigned>((replica_count - 1) / 2);
    config.view_timeout = 200ms;
    config.settle = 0s;
    config.watchdog = false;
    live.assign(nodes, true);

    // Discovery meets every peer at once: the inits run on a thread each (as the two-instance tests do).
    std::vector<std::future<Commpass>> inits;
    inits.reserve(nodes);
    for (std::uint16_t index = 0; index < nodes; ++index) {
      inits.push_back(std::async(std::launch::async, [this, index] {
        return Commpass::init(
            "lo", config.peers,
            Commpass::Options{.backend = backends::Kind::UDP, .port = static_cast<std::uint16_t>(BASE_PORT + index)});
      }));
    }
    for (auto &init : inits) {
      instances.push_back(std::make_unique<Commpass>(init.get()));
    }

    // A replica keeps a reference to its configuration: each one gets its own copy, in a deque so the copies stay in
    // place.
    for (std::size_t index = 0; index < replica_count; ++index) {
      replica_configs.push_back(config);
      if (index < timeouts.size()) {
        replica_configs.back().view_timeout = timeouts[index];
      }
      replicas.push_back(std::make_unique<vr::Replica>(*instances[index], replica_configs.back(), index));
      replicas.back()->start();
    }

    client = std::make_unique<vr::ClientNode>(*instances[replica_count], config, 0);
    client->register_reply_routine();
  }

  /** Steps every live replica once, then the client: its step also scans its retransmissions. */
  void step_all() {
    for (std::size_t index = 0; index < replicas.size(); ++index) {
      if (live[index]) {
        (void) instances[index]->step(1ms);
      }
    }
    client->step();
  }

  /**
   * Steps while `done` does not hold and `budget` has not elapsed. A `done` that never holds steps for the whole
   * budget: the tests use one to give an injected message the time to take its effect.
   * \return whether `done` held
   */
  bool run_until(const std::function<bool()> &done, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
      step_all();
      if (done()) {
        return true;
      }
    }
    return done();
  }

  /** The primary of view 0 dies: stepped no more, its loop stopped. */
  void kill_primary() {
    live[0] = false;
    instances[0]->stop();
  }
};
}  // namespace

TEST(VrViewChange, TheBackupsElectTheNextPrimaryWhenThePrimaryFallsSilent) {
  Rig rig;
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->completed() >= 10; }, 5000ms))
      << "the normal case before the kill";
  const std::uint64_t old_commit = rig.replicas[0]->commit_number();

  rig.kill_primary();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done(); }, 5000ms))
      << "the clients complete at the new primary: " << rig.client->completed();

  EXPECT_TRUE(rig.replicas[1]->is_primary()) << "view 1's primary is replica 1";
  EXPECT_EQ(rig.replicas[1]->view(), 1U);
  EXPECT_EQ(rig.replicas[2]->view(), 1U);
  EXPECT_EQ(rig.replicas[2]->status(), vr::Status::NORMAL);
  EXPECT_FALSE(rig.replicas[2]->is_primary());
  EXPECT_EQ(rig.client->completed(), 50U);
  EXPECT_EQ(rig.client->issued(), 50U)
      << "every request replied once: a double completion would leave issued below completed";
  EXPECT_GE(rig.replicas[1]->commit_number(), old_commit) << "the merged log keeps every op the old primary committed";
  EXPECT_GE(rig.replicas[1]->op_number(), 50U);
  EXPECT_LE(rig.replicas[2]->commit_number(), rig.replicas[1]->commit_number());
  EXPECT_EQ(rig.client->primary_index(), 1U) << "the client learned the primary from the reply's view";
}

// A START-VIEW-CHANGE for the view the replicas already serve opens no change.
TEST(VrViewChange, AStaleViewChangeMessageIsIgnored) {
  Rig rig;
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->completed() >= 10; }, 5000ms));
  rig.kill_primary();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done() && rig.replicas[1]->is_primary(); }, 5000ms));
  const std::uint64_t op_before = rig.replicas[1]->op_number();

  vr::VrMessage stale{};
  stale.type = vr::MsgType::START_VIEW_CHANGE;
  stale.view = 1;  // the view they serve: its change is over
  rig.instances[3]->backend().send(rig.instances[3]->cluster().position("r2"), stale);
  rig.instances[3]->backend().send(rig.instances[3]->cluster().position("r1"), stale);
  (void) rig.run_until([] { return false; }, 400ms);

  EXPECT_EQ(rig.replicas[2]->view(), 1U);
  EXPECT_EQ(rig.replicas[2]->status(), vr::Status::NORMAL);
  EXPECT_TRUE(rig.replicas[1]->is_primary());
  EXPECT_EQ(rig.replicas[1]->op_number(), op_before) << "no view change, no re-prepare";
}

// A client's request at a backup is dropped; its retransmission rotates to the primary and the reply names the
// primary.
TEST(VrViewChange, AClientsRequestAtABackupIsDroppedAndTheRetryFindsThePrimary) {
  Rig rig(1, 1);
  rig.client->set_primary_index(2);  // a backup
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done(); }, 3000ms)) << "the retry reached the primary";

  EXPECT_EQ(rig.replicas[0]->op_number(), 1U) << "the primary opened the op";
  EXPECT_EQ(rig.replicas[2]->op_number(), rig.replicas[0]->op_number())
      << "the backup followed the PREPARE, it led nothing";
  EXPECT_FALSE(rig.replicas[2]->is_primary());
  EXPECT_EQ(rig.client->completed(), 1U);
  EXPECT_EQ(rig.client->primary_index(), 0U) << "learned from the reply's view";
}

// A run that kills the primary must not depend on the first PREPARE for its timing: a primary dead before any request
// is replaced too. The backups' timer runs from the start; a live primary heartbeats a COMMIT at a quarter of it.
TEST(VrViewChange, APrimaryDeadBeforeTheFirstRequestIsReplaced) {
  Rig rig(20, 2);
  rig.kill_primary();
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done(); }, 5000ms)) << "completed " << rig.client->completed();
  EXPECT_TRUE(rig.replicas[1]->is_primary());
  EXPECT_EQ(rig.replicas[1]->view(), 1U);
  EXPECT_EQ(rig.client->primary_index(), 1U);
}

// The new primary's own log must take part in the merge from the moment it joins the change, not from the moment
// its own START-VIEW-CHANGE quorum fires. The setup: five replicas (f = 2), the primary dead, only replica 2
// suspecting. The others' timers are long, and replicas 3 and 4 are stepped no more. So replica 1, the primary of
// view 1, hears one suspicion and joins, and its own quorum can never fire. A DO-VIEW-CHANGE quorum reached without
// its header would merge the others' logs alone. It could drop an op that replica 1 alone held committed with the
// old primary.
TEST(VrViewChange, TheNewPrimarysOwnLogJoinsTheMergeWhenItJoinsTheChange) {
  Rig rig(20, 1, 5, {10000ms, 10000ms, 200ms, 10000ms, 10000ms});
  rig.live[3] = false;
  rig.live[4] = false;
  rig.kill_primary();
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->status() == vr::Status::VIEW_CHANGE; }, 3000ms))
      << "replica 1 joins on replica 2's suspicion";

  const std::vector<std::size_t> candidates = rig.replicas[1]->merge_candidates();
  EXPECT_NE(std::ranges::find(candidates, 1U), candidates.end()) << "its own header is among the merge's candidates";
  EXPECT_FALSE(rig.replicas[1]->is_primary()) << "no quorum of suspicions yet: replica 1 leads nothing";
}

namespace {
/** Injects a frame from the client's instance at the replica `target` (the sender maps to no replica index). */
void inject(Rig &rig, std::size_t target, vr::VrMessage message) {
  rig.instances.back()->backend().send(rig.instances.back()->cluster().position("r" + std::to_string(target)), message);
}

/** A PREPARE of `view` for `op_number` with the commit point `commit`, the first request of client `client_id`. */
vr::VrMessage prepare_of(std::uint64_t view, std::uint64_t op_number, std::uint64_t commit, std::uint32_t client_id) {
  vr::VrMessage message{};
  message.type = vr::MsgType::PREPARE;
  message.view = view;
  message.op_number = op_number;
  message.commit_number = commit;
  message.client_id = client_id;
  message.req_number = 1;
  return message;
}
}  // namespace

// START-VIEW replaces a replica's log: its op number becomes the top of the merged log. The ops above it, accepted
// in the old view and outside the quorum's logs, are dropped, so one op number never names two ops.
//
// The setup: five replicas (f = 2). Replica 3 holds one op more than everyone, a PREPARE injected at it alone. It
// stays unstepped through the election, its log outside the quorum, and installs the new view afterwards.
TEST(VrViewChange, TheInstalledViewReplacesALongerLog) {
  Rig rig(20, 2, 5, {10000ms, 200ms, 200ms, 10000ms, 200ms});
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done(); }, 5000ms));

  const std::uint64_t top = rig.replicas[0]->op_number();
  inject(rig, 3, prepare_of(0, top + 1, rig.replicas[0]->commit_number(), 2000));
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[3]->op_number() == top + 1; }, 2000ms))
      << "replica 3 accepted the extra op";

  rig.kill_primary();
  rig.live[3] = false;
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms)) << "view 1 without replica 3";

  rig.live[3] = true;
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.replicas[3]->view() == 1 && rig.replicas[3]->status() == vr::Status::NORMAL; }, 3000ms))
      << "replica 3 installs view 1";
  EXPECT_EQ(rig.replicas[3]->op_number(), rig.replicas[1]->op_number()) << "the installed log replaces the longer one";
  EXPECT_EQ(rig.replicas[3]->op_number(), top);
}

// A replica changing to view v+1 ignores a START-VIEW of view v and below: it never goes back.
TEST(VrViewChange, AStartViewBelowThePendingViewIsIgnored) {
  Rig rig(20, 1, 3, {10000ms, 10000ms, 200ms});
  rig.kill_primary();
  rig.live[1] = false;  // replica 2 suspects alone: no quorum, its pending view climbs
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[2]->pending_view() >= 2; }, 3000ms)) << "pending view 2 or more";

  vr::VrMessage start_view{};
  start_view.type = vr::MsgType::START_VIEW;
  start_view.view = 1;
  start_view.op_number = rig.replicas[2]->op_number();
  start_view.commit_number = rig.replicas[2]->commit_number();
  inject(rig, 2, start_view);
  (void) rig.run_until([] { return false; }, 300ms);

  EXPECT_EQ(rig.replicas[2]->status(), vr::Status::VIEW_CHANGE)
      << "a START-VIEW below the pending view installs nothing";
  EXPECT_EQ(rig.replicas[2]->view(), 0U);
}

// A late DO-VIEW-CHANGE for an earlier view the replica also leads fires no merge of the pending view. With three
// replicas, replica 1 leads views 1 and 4. The merge needs the pending view's quorum, not any view's.
TEST(VrViewChange, ALateDoViewChangeOfAnEarlierViewFiresNoMerge) {
  Rig rig(20, 1, 3, {10000ms, 200ms, 10000ms});
  rig.kill_primary();
  rig.live[2] = false;  // replica 1 suspects alone: pending 1, 2, 3, 4
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->pending_view() >= 4; }, 5000ms)) << "pending view 4";

  vr::VrMessage late{};
  late.type = vr::MsgType::DO_VIEW_CHANGE;
  late.view = 1;
  late.last_normal_view = 0;
  late.op_number = rig.replicas[1]->op_number();
  late.commit_number = rig.replicas[1]->commit_number();
  inject(rig, 1, late);
  (void) rig.run_until([] { return false; }, 300ms);

  EXPECT_FALSE(rig.replicas[1]->is_primary()) << "no quorum of the pending view: no primary";
  EXPECT_EQ(rig.replicas[1]->status(), vr::Status::VIEW_CHANGE);
}

// A replica whose commit point lags the chosen log's installs the view. The merged tail starts at the chosen log's
// commit point, which the header carries, not at the receiver's own.
TEST(VrViewChange, AReplicaWhoseCommitLagsTheChosenLogInstallsTheView) {
  Rig rig(20, 1, 3);  // one timer for all: the primary's heartbeat is a quarter of its own view timeout
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.client->done() && rig.replicas[2]->commit_number() == rig.replicas[0]->commit_number(); },
      5000ms));

  // After the two PREPAREs, replica 1 holds op top+2 and commit top+1. Replica 2 holds op top and commit top.
  rig.kill_primary();
  const std::uint64_t top = rig.replicas[1]->op_number();
  inject(rig, 1, prepare_of(0, top + 1, top, 2001));
  inject(rig, 1, prepare_of(0, top + 2, top + 1, 2002));
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->commit_number() == top + 1; }, 2000ms));

  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms))
      << "replica 1 leads view 1 with the chosen log";
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.replicas[2]->view() == 1 && rig.replicas[2]->status() == vr::Status::NORMAL; }, 3000ms))
      << "replica 2 installs view 1 although its commit lagged";
  EXPECT_EQ(rig.replicas[2]->op_number(), top + 2);
  EXPECT_GE(rig.replicas[2]->commit_number(), top + 1);
}

// The client's primary moves with the view, forward only. If it followed any reply's view, a late reply from an
// earlier view would send the next request back to the old primary.
TEST(VrViewChange, AClientsPrimaryNeverGoesBackToAnEarlierView) {
  Rig rig;
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->completed() >= 10; }, 5000ms));
  rig.kill_primary();
  // The load runs out first. With replies still coming from the new primary, a flip back would be undone by the next
  // one within the window, and the test would see nothing.
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.client->done() && rig.replicas[1]->is_primary() && rig.client->primary_index() == 1; }, 5000ms));

  vr::VrMessage late{};
  late.type = vr::MsgType::REPLY;
  late.view = 0;  // a reply of the old view, delayed past the change
  late.client_id = 0;
  late.req_number = 1;
  rig.instances[2]->backend().send(rig.instances[2]->cluster().position("c0"), late);
  (void) rig.run_until([] { return false; }, 300ms);

  EXPECT_EQ(rig.client->primary_index(), 1U) << "the old view's reply moved the client's primary back";
}

// A changing replica takes no COMMIT: the COMMIT receive has a status guard. A replica in the middle of a view
// change still carries the old view number, so an old primary's COMMIT would pass a check of the view alone. It
// would move the replica's commit point and re-arm its view timer.
TEST(VrViewChange, AnOldPrimarysCommitDoesNotReachAChangingReplica) {
  Rig rig(20, 1, 3, {10000ms, 200ms, 10000ms});
  rig.kill_primary();
  rig.live[2] = false;  // replica 1 suspects alone and stays in the change
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->status() == vr::Status::VIEW_CHANGE; }, 5000ms));

  const std::uint64_t commit_before = rig.replicas[1]->commit_number();
  vr::VrMessage commit{};
  commit.type = vr::MsgType::COMMIT;
  commit.view = rig.replicas[1]->view();  // the old primary's view: the one the changing replica still carries
  commit.op_number = commit_before + 1;
  commit.commit_number = commit_before + 1;
  inject(rig, 1, commit);
  (void) rig.run_until([] { return false; }, 300ms);

  EXPECT_EQ(rig.replicas[1]->commit_number(), commit_before) << "a changing replica took an old primary's COMMIT";
  EXPECT_EQ(rig.replicas[1]->status(), vr::Status::VIEW_CHANGE);
}

// --- the state fetch ---
// A replica whose commit lagged the chosen log's installs the view with a hole in its real log. The hole is the ops
// between its own commit point and the chosen log's. They were committed, so the tail does not carry them, while
// its applied count ran past them. It asks the new primary for the range (GET-STATE). The primary answers from its
// log, one entry per frame (NEW-STATE-OP). The replica files them in order: its log equals the primary's and nothing
// is applied twice.

/** The flags of the fetch's tests: executing backups, which keep the real log the fetch fills. */
vr::Flags executing() {
  vr::Flags flags;
  flags.execute_replicas = true;
  return flags;
}

/**
 * The lagging scenario: replica 1 alone accepts ops top+1 (committed) and top+2 after the primary's death, and the
 * change makes it primary. The function returns in the iteration replica 1 took the lead. In that iteration it has
 * sent its START-VIEW and replica 2, stepped after it, has installed and asked for the hole. The answer comes in the
 * next iteration.
 * \return `top`, replica 1's op number before the two ops
 */
std::uint64_t lagging_change(Rig &rig) {
  rig.client->issue_first_requests();
  EXPECT_TRUE(rig.run_until(
      [&] { return rig.client->done() && rig.replicas[2]->commit_number() == rig.replicas[0]->commit_number(); },
      5000ms));

  rig.kill_primary();
  const std::uint64_t top = rig.replicas[1]->op_number();
  inject(rig, 1, prepare_of(0, top + 1, top, 2001));
  inject(rig, 1, prepare_of(0, top + 2, top + 1, 2002));
  EXPECT_TRUE(rig.run_until([&] { return rig.replicas[1]->commit_number() == top + 1; }, 2000ms));

  EXPECT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms))
      << "replica 1 leads view 1 with the chosen log";
  return top;
}

/** Whether replica 2 serves view 1 in the normal status. */
bool installed_view_1(const Rig &rig) {
  return rig.replicas[2]->view() == 1 && rig.replicas[2]->status() == vr::Status::NORMAL;
}

TEST(VrViewChange, ALaggingMergerFetchesTheEntriesItMissed) {
  Rig rig(20, 1, 3, {}, executing());
  const std::uint64_t top = lagging_change(rig);
  ASSERT_TRUE(rig.run_until(
      [&] { return installed_view_1(rig) && rig.replicas[2]->logged() == rig.replicas[1]->logged(); }, 3000ms))
      << "the missing entry never arrived: logged " << rig.replicas[2]->logged() << " against the primary's "
      << rig.replicas[1]->logged();

  EXPECT_EQ(rig.replicas[2]->logged(), top + 2) << "the log is the ops 1 .. top+2, no hole";
  EXPECT_EQ(rig.replicas[2]->applied_count(), rig.replicas[2]->commit_number())
      << "the committed ops applied once each, after their entries arrived";
  EXPECT_EQ(rig.replicas[1]->logged(), top + 2);
}

// A primary that keeps the real log appends its own ops to it. When a change makes it a backup, it applies what
// commits next from that log, as any backup does. So the ops it logged as primary must count as held. Otherwise the
// new ops sit above a hole the replica believes it has, and it applies none of them. Here the primary of view 0
// serves twenty requests, falls silent through the election, comes back as a backup of view 1 and accepts two ops.
TEST(VrViewChange, ADemotedPrimaryAppliesWhatCommitsAfterItsOwnLog) {
  vr::Flags flags = executing();
  flags.log = true;
  Rig rig(20, 1, 3, {}, flags);
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.client->done() && rig.replicas[2]->commit_number() == rig.replicas[0]->commit_number(); },
      5000ms));
  const std::uint64_t top = rig.replicas[0]->commit_number();
  ASSERT_EQ(rig.replicas[0]->logged(), top) << "the primary logged every op it opened";
  ASSERT_EQ(rig.replicas[0]->applied_count(), top) << "and executed each as it committed";

  rig.live[0] = false;  // silent, not dead: its socket keeps what the others send it
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms));
  rig.live[0] = true;
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.replicas[0]->view() == 1 && rig.replicas[0]->status() == vr::Status::NORMAL; }, 5000ms))
      << "the old primary never installed view 1";
  ASSERT_FALSE(rig.replicas[0]->is_primary());

  // Two ops of view 1 at the demoted primary. The second carries the commit point of the first.
  inject(rig, 0, prepare_of(1, top + 1, top, 2001));
  inject(rig, 0, prepare_of(1, top + 2, top + 1, 2002));
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[0]->commit_number() == top + 1; }, 2000ms));

  EXPECT_TRUE(rig.run_until([&] { return rig.replicas[0]->applied_count() == top + 1; }, 1000ms))
      << "the demoted primary applied " << rig.replicas[0]->applied_count() << " ops of the " << top + 1
      << " committed: its own " << top << " logged ops did not count as held";
}

TEST(VrViewChange, ADuplicateNewStateAppliesNothingTwice) {
  Rig rig(20, 1, 3, {}, executing());
  const std::uint64_t top = lagging_change(rig);
  ASSERT_TRUE(rig.run_until([&] { return installed_view_1(rig) && rig.replicas[2]->logged() == top + 2; }, 3000ms));

  vr::VrMessage again{};
  again.type = vr::MsgType::NEW_STATE_OP;
  again.view = 1;
  again.op_number = top + 1;
  again.client_id = 2001;
  again.req_number = 1;
  inject(rig, 2, again);
  (void) rig.run_until([] { return false; }, 200ms);

  EXPECT_EQ(rig.replicas[2]->logged(), top + 2) << "a duplicate entry was filed again";
  EXPECT_EQ(rig.replicas[2]->applied_count(), rig.replicas[2]->commit_number());
}

TEST(VrViewChange, ANewStateOfAnotherViewIsIgnored) {
  // Replica 2's view timer is long: with the new primary stopped below, it must stay in view 1. It joins the first
  // change on replica 1's START-VIEW-CHANGE, not on its own suspicion.
  Rig rig(20, 1, 3, {200ms, 200ms, 10000ms}, executing());
  const std::uint64_t top = lagging_change(rig);
  ASSERT_TRUE(installed_view_1(rig))
      << "replica 2, stepped after the new primary in its iteration, installs the view then";
  rig.live[1] = false;  // the new primary answers nothing: the hole at top+1 stays while no NEW-STATE-OP arrives
  ASSERT_EQ(rig.replicas[2]->logged(), top + 1) << "the hole: ops 1 .. top and top+2";

  vr::VrMessage other{};
  other.type = vr::MsgType::NEW_STATE_OP;
  other.view = 7;
  other.op_number = top + 1;
  other.client_id = 2001;
  other.req_number = 1;
  inject(rig, 2, other);
  (void) rig.run_until([] { return false; }, 200ms);
  EXPECT_EQ(rig.replicas[2]->logged(), top + 1) << "an entry of another view was filed";

  other.view = 1;
  inject(rig, 2, other);
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[2]->logged() == top + 2; }, 1000ms))
      << "the entry of the installed view was not filed";
  EXPECT_EQ(rig.replicas[2]->applied_count(), rig.replicas[2]->commit_number());
}

// The new primary itself may be the merger whose commit lagged, when the chosen log is another replica's. A primary
// cannot ask itself. It asks the chosen log's sender, and any replica of the view answers a GET-STATE.
TEST(VrViewChange, ANewPrimaryWhoseOwnLogLaggedFetchesFromTheChosenLogsSender) {
  Rig rig(20, 1, 3, {}, executing());
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.client->done() && rig.replicas[1]->commit_number() == rig.replicas[0]->commit_number(); },
      5000ms));

  // After the two PREPAREs, replica 2 holds op top+2 and commit top+1. Replica 1, the next primary, holds op top and
  // commit top.
  rig.kill_primary();
  const std::uint64_t top = rig.replicas[2]->op_number();
  inject(rig, 2, prepare_of(0, top + 1, top, 2001));
  inject(rig, 2, prepare_of(0, top + 2, top + 1, 2002));
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[2]->commit_number() == top + 1; }, 2000ms));

  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms))
      << "replica 1 leads view 1 with replica 2's log";
  ASSERT_TRUE(rig.run_until(
      [&] {
        return rig.replicas[1]->logged() == top + 2
            && rig.replicas[1]->applied_count() == rig.replicas[1]->commit_number();
      },
      3000ms))
      << "the primary's hole at op " << top + 1 << " was never filled: logged " << rig.replicas[1]->logged();
}

// The install truncates the real log too: an op this replica accepted above the merged top is gone from it. An op
// number issued again never meets a stale entry.
TEST(VrViewChange, AnInstalledViewTruncatesTheRealLogAboveTheMergedTop) {
  Rig rig(20, 2, 5, {10000ms, 200ms, 200ms, 10000ms, 200ms}, executing());
  rig.client->issue_first_requests();
  ASSERT_TRUE(rig.run_until([&] { return rig.client->done(); }, 5000ms));

  const std::uint64_t top = rig.replicas[0]->op_number();
  inject(rig, 3, prepare_of(0, top + 1, rig.replicas[0]->commit_number(), 2000));
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[3]->op_number() == top + 1; }, 2000ms));
  ASSERT_EQ(rig.replicas[3]->logged(), top + 1) << "the extra op is in the real log";

  rig.kill_primary();
  rig.live[3] = false;
  ASSERT_TRUE(rig.run_until([&] { return rig.replicas[1]->is_primary(); }, 5000ms));

  rig.live[3] = true;
  ASSERT_TRUE(rig.run_until(
      [&] { return rig.replicas[3]->view() == 1 && rig.replicas[3]->status() == vr::Status::NORMAL; }, 3000ms));
  EXPECT_EQ(rig.replicas[3]->op_number(), top);
  EXPECT_EQ(rig.replicas[3]->logged(), top) << "the real log holds no op above the merged top";
}
