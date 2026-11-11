#include "backends/backend.h"
#include "commpass.h"
#include "privilege.h"
#include "probe_backend.h"
#include "runtime/actions/routine_table.h"
#include "runtime/loop.h"
#include "runtime/registers/engine.h"
#include "runtime/registers/message.h"
#include "runtime/registers/register.h"
#include "system/cluster.h"
#include "system/role.h"
#include "utils/constants.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <gtest/gtest.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <unistd.h>

using namespace commpass;
using namespace register_test;

// Membership-role behaviour of the register engine, over fabricated clusters.
// The rigs follow the pattern of probe_backend.h: remote roles come off the
// serialization blob. The local role is set on the cluster's LocalSystem
// before the engine is built, exactly what Commpass::init does with
// Options::role.
//
// The engine's two identity spaces, pinned here:
// - Member rank (the wid): the position in the (IP, port) sort over all nodes,
//   any role. The port tells two processes on one host apart (PortTwinRig).
// - Replica rank (batch ranks, votes): the same sort filtered to Role::MEMBER.

namespace {

constexpr std::size_t VALUE_SIZE = 2;
constexpr auto DEADLINE = std::chrono::milliseconds(50);
constexpr std::array<std::uint8_t, VALUE_SIZE> WRITTEN_VALUE{0x11, 0x12};

/** ProbeBackend that mirrors the captured request back as a READ_REPLY from
 *  `peer` on the next receive pump (the pattern of register_batch_test.cpp, reply-only). */
class ReplyingBackend : public ProbeBackend {
 public:
  net::Position peer;
  bool reply{false};
  std::array<std::uint8_t, VALUE_SIZE> payload{0xab, 0xcd};

  std::size_t poll(std::size_t /*unused*/, backends::FrameSink &sink) override {
    if (!reply || !peer.known() || last_sent.size() < sizeof(registers::RegisterHeader)) {
      return 0;
    }

    const auto captured = header_of(last_sent);
    Wire frame(registers::MsgType::READ_REPLY, captured.reg_id, captured.op_id, 0, payload);
    auto packet = frame.packet();
    net::Frame<> message(peer, packet);
    sink(message);
    return 1;
  }
};

/**
 * Mixed cluster, local MEMBER: two member peers and one CLIENT peer. The
 * sorted IPs are 10.1.2.3 < 10.1.2.4 < 10.1.2.5 < 127.0.0.1 on "lo". They give
 * member ranks 0..3 with the local node last, and replica ranks
 * {0: 10.1.2.3, 1: 10.1.2.4, 2: local}. The client peer sits between them in
 * the wid space and in no replica slot.
 */
struct MixedRig {
  system::Cluster cluster{std::string("lo")};
  ReplyingBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg_id{};

  MixedRig() {
    test_support::assign_positions(cluster,
                                   {{.name = "member-0", .ip = "10.1.2.3"},
                                    {.name = "member-1", .ip = "10.1.2.4"},
                                    {.name = "client-0", .ip = "10.1.2.5", .role = system::Role::CLIENT}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "member-0"));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.4"), "member-1"));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.5"), "client-0", system::Role::CLIENT));

    engine.emplace(&backend, cluster, loop);
    reg_id = engine->create("slot", VALUE_SIZE, {});
  }

  [[nodiscard]] registers::Register<std::uint16_t> reg() { return {*engine, reg_id}; }

  [[nodiscard]] const system::RemoteSystem &peer(std::size_t n) const { return cluster.remotes()[n]; }

  void deliver_from(const system::RemoteSystem &sender, registers::MsgType type, std::uint64_t op_id,
                    std::span<const std::uint8_t> value) {
    Wire wire(type, reg_id, op_id, 0, value);
    auto packet = wire.packet();
    net::Frame<> frame(sender.position(), packet);
    loop.routines().execute(frame);
  }
};

/**
 * Client first in the (IP, port) tuple sort. Every node here holds the
 * default port, so the IPs alone separate them: client 10.1.2.3, members
 * 10.1.2.4 and 10.1.2.5, local MEMBER.
 * - Member ranks: {0: client, 1: 10.1.2.4, 2: 10.1.2.5, 3: local}.
 * - Replica ranks: {0: 10.1.2.4, 1: 10.1.2.5, 2: local}.
 *
 * Every replying member's two ranks differ here (10.1.2.4 is member 1 but
 * replica 0). That pins the translation from member rank to replica rank at
 * the reply intake. A mutant that votes with the sender's member rank directly
 * cannot pass here, while it would on a rig whose client sorts last.
 */
struct ClientFirstRig {
  system::Cluster cluster{std::string("lo")};
  ReplyingBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg_id{};

  ClientFirstRig() {
    test_support::assign_positions(cluster,
                                   {{.name = "client-0", .ip = "10.1.2.3", .role = system::Role::CLIENT},
                                    {.name = "member-0", .ip = "10.1.2.4"},
                                    {.name = "member-1", .ip = "10.1.2.5"}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "client-0", system::Role::CLIENT));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.4"), "member-0"));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.5"), "member-1"));

    engine.emplace(&backend, cluster, loop);
    reg_id = engine->create("slot", VALUE_SIZE, {});
  }

  [[nodiscard]] registers::Register<std::uint16_t> reg() { return {*engine, reg_id}; }
};

/** Local CLIENT over two member peers: replica ranks {0: 10.1.2.3,
 *  1: 10.1.2.4}; the local node has wid 2 and no replica rank at all. */
struct ClientRig {
  system::Cluster cluster{std::string("lo")};
  ReplyingBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg_id{};

  ClientRig() {
    test_support::assign_positions(cluster,
                                   {{.name = "member-0", .ip = "10.1.2.3"}, {.name = "member-1", .ip = "10.1.2.4"}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "member-0"));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.4"), "member-1"));
    cluster.local().set_role(system::Role::CLIENT);  // what Options::role does at init

    engine.emplace(&backend, cluster, loop);
    reg_id = engine->create("slot", VALUE_SIZE, {});
  }

  [[nodiscard]] registers::Register<std::uint16_t> reg() { return {*engine, reg_id}; }
};

/**
 * Two processes per host: the member order is the (IP, port) tuple sort, not
 * the IP sort. Four remotes are added in an order that is not the tuple order.
 * There are two co-hosted pairs: one on 10.1.2.4, and one on 127.0.0.1 where
 * the local process itself is the higher-port twin.
 *
 * - rank 0: 10.1.2.3, DEFAULT, "low".
 * - rank 1: 10.1.2.4, DEFAULT, "twin-lo".
 * - rank 2: 10.1.2.4, DEFAULT + 1, "twin-hi".
 * - rank 3: 127.0.0.1, DEFAULT, "host-twin".
 * - rank 4: 127.0.0.1, DEFAULT + 1, the local process.
 *
 * Every node is a MEMBER, so member and replica ranks coincide and a batch
 * rank names the position directly. The cluster numbers the peers from the
 * list; the remotes are still added out of that order.
 */
struct PortTwinRig {
  system::Cluster cluster{std::string("lo")};
  ReplyingBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg_id{};

  PortTwinRig() {
    // The local port comes before the positions: the local endpoint is part of the sort.
    cluster.local().set_port(constants::DEFAULT_PORT + 1);
    test_support::assign_positions(
        cluster,
        {{.name = "twin-hi", .ip = "10.1.2.4", .port = static_cast<std::uint16_t>(constants::DEFAULT_PORT + 1)},
         {.name = "host-twin", .ip = "127.0.0.1", .port = constants::DEFAULT_PORT},
         {.name = "twin-lo", .ip = "10.1.2.4", .port = constants::DEFAULT_PORT},
         {.name = "low", .ip = "10.1.2.3", .port = constants::DEFAULT_PORT}});

    cluster.add_remote(
        make_remote(net::IpAddress("10.1.2.4"), "twin-hi", system::Role::MEMBER, constants::DEFAULT_PORT + 1));
    cluster.add_remote(
        make_remote(net::IpAddress("127.0.0.1"), "host-twin", system::Role::MEMBER, constants::DEFAULT_PORT));
    cluster.add_remote(
        make_remote(net::IpAddress("10.1.2.4"), "twin-lo", system::Role::MEMBER, constants::DEFAULT_PORT));
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "low", system::Role::MEMBER, constants::DEFAULT_PORT));

    engine.emplace(&backend, cluster, loop);
    reg_id = engine->create("slot", VALUE_SIZE, {});
  }

  [[nodiscard]] registers::Register<std::uint16_t> reg() { return {*engine, reg_id}; }

  /** A peer by name: the rig's remotes are added out of rank order. */
  [[nodiscard]] const system::RemoteSystem &peer(const std::string &name) const { return cluster.remote(name); }
};

}  // namespace

// One (IP, port) sort, two spaces: replicas() counts only the MEMBER-role nodes,
// wid spans every node, and batch rank arguments address the replica space.
TEST(RegisterRole, MixedClusterSplitsRankSpaces) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  MixedRig rig;
  EXPECT_EQ(rig.engine->members(), 4U) << "every node is a member of the wid space";
  EXPECT_EQ(rig.engine->replicas(), 3U) << "the client hosts no replica";
  // 127.0.0.1 sorts after the three 10.x peers: last member rank, last replica.
  EXPECT_EQ(rig.engine->wid(), 3U);
  EXPECT_EQ(rig.engine->self(), 2U);

  auto reg = rig.reg();
  EXPECT_EQ(reg.replicas(), 3U);
  EXPECT_EQ(reg.wid(), 3U);
  EXPECT_EQ(reg.self(), 2U);

  // Batch ranks are replica indices: replicas() is one past the last.
  auto batch = reg.batch();
  EXPECT_THROW(batch.read(reg.replicas()), commpass::LogicError);
}

// A member serves a request from a client-role sender exactly like any other
// request. The reply cache is indexed by the sender's member rank, which a
// client owns even though it owns no replica rank.
TEST(RegisterRole, MemberServesClientRoleSender) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  MixedRig rig;
  const auto &client = rig.peer(2);  // 10.1.2.5, Role::CLIENT
  ASSERT_EQ(client.role(), system::Role::CLIENT);

  rig.deliver_from(client, registers::MsgType::WRITE, 1, WRITTEN_VALUE);
  ASSERT_EQ(rig.backend.sends, 1U) << "the client's request must be served";
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::WRITE_ACK);

  rig.deliver_from(client, registers::MsgType::READ, 2, {});
  ASSERT_EQ(rig.backend.sends, 2U);
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::READ_REPLY);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], WRITTEN_VALUE[0]);
  const auto first_reply = rig.backend.last_sent;

  // Exactly-once holds for the client too: a retransmission replays from the
  // client's own member-rank cache entry, byte-identical.
  rig.deliver_from(client, registers::MsgType::READ, 2, {});
  ASSERT_EQ(rig.backend.sends, 3U);
  EXPECT_EQ(rig.backend.last_sent, first_reply);
}

// A batch fan-out issues one packet per remote replica and nothing to the
// client peer: it hosts no slot a request could act on.
TEST(RegisterRole, BatchFanOutTargetsReplicasOnly) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  MixedRig rig;
  auto reg = rig.reg();
  auto batch = reg.batch();
  for (std::size_t rank = 0; rank < reg.replicas(); ++rank) {
    batch.read(rank);
  }

  // The self read satisfies k = 1 inline, so the await returns right after
  // issuing every queued remote operation exactly once: no retransmissions
  // to muddy the send count.
  EXPECT_TRUE(batch.await(1, DEADLINE));
  EXPECT_TRUE(batch.ok(reg.self())) << "the self read executed inline";

  // Two remote replicas, one request each; the client peer got nothing.
  EXPECT_EQ(rig.backend.sends, 2U);
}

// A reply votes in replica space: the sender resolves to its member rank
// first, and the engine must translate that to the replica index before
// touching the vote tables. With the client holding the lowest IP the two
// spaces are offset by one for every replying member. A mutant that uses the
// member rank directly finds no queued operation at that slot and never marks
// the vote: this await then times out.
TEST(RegisterRole, ReplyFromMemberVotesAtItsReplicaSlot) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  ClientFirstRig rig;
  ASSERT_EQ(rig.engine->members(), 4U);
  ASSERT_EQ(rig.engine->replicas(), 3U);
  auto reg = rig.reg();

  // Replica 0 is 10.1.2.4, member rank 1 (the client sits at member 0).
  rig.backend.peer = rig.cluster.remotes()[1].position();
  rig.backend.reply = true;

  auto batch = reg.batch();
  batch.read(0);
  ASSERT_TRUE(batch.await(1, DEADLINE)) << "the reply must vote at replica 0, the rank the read named";
  EXPECT_TRUE(batch.ok(0));
  EXPECT_FALSE(batch.ok(1)) << "the vote must not land at the sender's member rank";
  EXPECT_FALSE(batch.ok(2));
  EXPECT_EQ(batch.value(0), 0xcdabU);  // little-endian {0xab, 0xcd}
}

// A reply from a client-role sender is dropped before the vote tables: a
// client hosts no replica, so it has no answer to give. The crossed-space
// mutant above would instead read the client's member rank 0 as replica 0
// and mark the very vote this batch is waiting for.
TEST(RegisterRole, ReplyFromClientSenderIsDropped) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  ClientFirstRig rig;
  auto reg = rig.reg();

  // The request goes to replica 0 (10.1.2.4); the reply is forged from the
  // client remote (10.1.2.3, member rank 0), mirroring the request's op_id.
  rig.backend.peer = rig.cluster.remotes()[0].position();
  rig.backend.reply = true;

  auto batch = reg.batch();
  batch.read(0);
  EXPECT_FALSE(batch.await(1, DEADLINE)) << "a client's reply must not satisfy the await";
  EXPECT_FALSE(batch.ok(0)) << "a client's reply must not vote for the replica the read named";
}

// A CLIENT node never serves: an incoming request is dropped without a
// reply. The receive action is registered (the client needs reply intake),
// which is exactly why the drop must happen inside serve_primitive.
TEST(RegisterRole, LocalClientDropsIncomingRequests) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  ClientRig rig;
  Wire wire(registers::MsgType::READ, rig.reg_id, 1, 0, {});
  auto packet = wire.packet();
  net::Frame<> frame(rig.cluster.remotes().front().position(), packet);
  rig.loop.routines().execute(frame);
  EXPECT_EQ(rig.backend.sends, 0U) << "a client must not answer a primitive request";
}

// On a client, self() throws (there is no replica rank to return) while
// wid() keeps working: it is the identity tags are minted from.
TEST(RegisterRole, LocalClientSelfThrowsWidWorks) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  ClientRig rig;
  EXPECT_EQ(rig.engine->members(), 3U);
  EXPECT_EQ(rig.engine->replicas(), 2U);
  EXPECT_EQ(rig.engine->wid(), 2U) << "127.0.0.1 sorts after the two 10.x members";

  try {
    (void) rig.engine->self();
    FAIL() << "a client owns no replica rank";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_USE);
  }

  const auto reg = rig.reg();
  EXPECT_EQ(reg.wid(), 2U);
  EXPECT_THROW((void) reg.self(), commpass::LogicError);
}

// A client's batch is fully remote: every rank is a replica peer, and a
// synthesized reply from the addressed replica satisfies await(1).
TEST(RegisterRole, LocalClientBatchCompletesOnReply) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  ClientRig rig;
  auto reg = rig.reg();

  // Rank 1 is 10.1.2.4 (the second-lowest IP); the mirroring backend answers
  // as that peer, so the reply resolves back to replica rank 1.
  rig.backend.peer = rig.cluster.remotes()[1].position();
  rig.backend.reply = true;

  auto batch = reg.batch();
  batch.read(1);
  ASSERT_TRUE(batch.await(1, DEADLINE));
  EXPECT_TRUE(batch.ok(1));
  EXPECT_EQ(batch.value(1), 0xcdabU);  // little-endian {0xab, 0xcd}
  EXPECT_EQ(rig.backend.sends, 1U);
}

// Two processes on one host are two distinct members. The order is the
// (IP, port) tuple sort, so co-hosted twins get distinct, adjacent ranks in
// port order, including the pair the local process itself belongs to. An
// IP-keyed sort would leave the twins on one equal key. Their order would be
// whatever an unstable sort does with a vector built in construction order.
// Two nodes of the same cluster would disagree on who is rank 1, that is, on
// who owns a wid.
TEST(RegisterRole, MemberOrderSortsByIpPortTuple) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  PortTwinRig rig;
  ASSERT_EQ(rig.engine->members(), 5U) << "five processes, four of them co-hosted in pairs";
  ASSERT_EQ(rig.engine->replicas(), 5U) << "every node is a MEMBER here";
  // The local process is 127.0.0.1 on the higher of the two ports this host
  // runs, so it sorts last, behind its own co-hosted twin.
  EXPECT_EQ(rig.engine->wid(), 4U);
  EXPECT_EQ(rig.engine->self(), 4U);

  auto reg = rig.reg();
  auto batch = reg.batch();
  for (std::size_t rank = 0; rank < reg.replicas(); ++rank) {
    batch.read(rank);
  }

  // The self read satisfies k = 1 inline; the await still issues every queued
  // remote operation first, in ascending rank order.
  EXPECT_TRUE(batch.await(1, DEADLINE));
  ASSERT_EQ(rig.backend.targets.size(), 4U) << "four remote replicas, one request each";
  EXPECT_EQ(rig.backend.targets[0], rig.peer("low").position());
  EXPECT_EQ(rig.backend.targets[1], rig.peer("twin-lo").position()) << "the lower port of the 10.1.2.4 pair";
  EXPECT_EQ(rig.backend.targets[2], rig.peer("twin-hi").position()) << "the higher port of the same host";
  EXPECT_EQ(rig.backend.targets[3], rig.peer("host-twin").position()) << "the local host's other process";
}

// A reply from the higher-port twin votes at the twin's own rank. The two
// co-hosted processes are addressed as separate replicas, so the rank a read
// named and the rank its reply resolves to must be the same one. An IP-keyed
// order would swap the twins here, and the reply would land (if anywhere) at
// the sibling's slot.
TEST(RegisterRole, ReplyFromCoHostedTwinVotesAtItsOwnRank) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  PortTwinRig rig;
  auto reg = rig.reg();
  rig.backend.peer = rig.peer("twin-hi").position();  // rank 2: 10.1.2.4 on the higher port
  rig.backend.reply = true;

  auto batch = reg.batch();
  batch.read(2);
  ASSERT_TRUE(batch.await(1, DEADLINE)) << "the twin's reply must vote at the rank the read named";
  EXPECT_TRUE(batch.ok(2));
  EXPECT_FALSE(batch.ok(1)) << "the vote must not land at the co-hosted sibling's rank";
  EXPECT_EQ(batch.value(2), 0xcdabU);  // little-endian {0xab, 0xcd}

  ASSERT_EQ(rig.backend.targets.size(), 1U);
  EXPECT_EQ(rig.backend.targets[0], rig.peer("twin-hi").position()) << "rank 2 addresses the higher-port twin";
}

// A cluster whose every node is a CLIENT has nobody to host a slot: the
// first create refuses. (A single-node MEMBER keeps the local fast path.)
TEST(RegisterRole, EmptyReplicaSetThrowsAtCreate) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  system::Cluster cluster{std::string("lo")};
  cluster.local().set_role(system::Role::CLIENT);
  ProbeBackend backend;
  runtime::Loop loop{&backend};
  registers::Engine engine(&backend, cluster, loop);

  try {
    (void) engine.create("slot", VALUE_SIZE, {});
    FAIL() << "a register with no replica to host it must be refused";
  } catch (const commpass::ConfigError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_CONFIG);
  }
}

// The instance's routine table is public, so a protocol or a test reads the keyed quorum's counters from the outside,
// as the quorum doc says. A single-node instance has none.
TEST(CommpassRoutines, TheRoutineTableIsReadFromOutsideTheFacade) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  commpass::Commpass instance = commpass::Commpass::init("lo");
  EXPECT_EQ(instance.routines().quorum_evictions(), 0U);
  EXPECT_EQ(instance.routines().quorum_late_votes(), 0U);
}
