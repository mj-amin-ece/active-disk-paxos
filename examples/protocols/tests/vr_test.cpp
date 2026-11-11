#include "command_line.h"
#include "vr_core.h"

#include <array>
#include <cstring>
#include <gtest/gtest.h>

TEST(VrCore, MessageIsTriviallyCopyable) {
  static_assert(std::is_trivially_copyable_v<vr::VrMessage>);
  vr::VrMessage message{};
  message.type = vr::MsgType::REQ;
  EXPECT_EQ(message.type, vr::MsgType::REQ);
}

// The library's keyed quorum tallies the PREPARE_OKs. The window only remembers which op reached it, and the commit
// cascades over consecutive quorate ops.
TEST(VrCore, AdvanceCommitCascadesInOrderOnly) {
  std::array<vr::OpSlot, vr::WINDOW> window{};
  for (std::uint64_t op = 1; op <= 3; ++op) {
    vr::open_op(window, op, 0, static_cast<std::uint32_t>(op));
  }
  EXPECT_TRUE(vr::mark_quorate(window, 1));
  EXPECT_TRUE(vr::mark_quorate(window, 3));  // op 2 not yet quorate
  EXPECT_EQ(vr::advance_commit(window, 0, 3), 1u);
  EXPECT_TRUE(vr::mark_quorate(window, 2));
  EXPECT_EQ(vr::advance_commit(window, 1, 3), 3u);
}

TEST(VrCore, MarkQuorateIgnoresAnotherOp) {
  std::array<vr::OpSlot, vr::WINDOW> window{};
  vr::open_op(window, 1, 0, 1);
  EXPECT_FALSE(vr::mark_quorate(window, 1 + vr::WINDOW)) << "the slot holds op 1, not the op a whole window later";
  EXPECT_FALSE(window[1].quorate);
  EXPECT_TRUE(vr::mark_quorate(window, 1));
  EXPECT_TRUE(window[1].quorate);
}

// A backup has three answers to a PREPARE: the ack of the next op, the second ack of a duplicate, the receive that
// holds one ahead of a gap. The op number alone decides between them.
TEST(VrCore, PrepareKindIsATrichotomy) {
  EXPECT_EQ(vr::prepare_kind(5, 5), vr::PrepareKind::DUPLICATE);
  EXPECT_EQ(vr::prepare_kind(3, 5), vr::PrepareKind::DUPLICATE);
  EXPECT_EQ(vr::prepare_kind(6, 5), vr::PrepareKind::NEXT);
  EXPECT_EQ(vr::prepare_kind(7, 5), vr::PrepareKind::GAP);
}

// The paper's "conditionally ack based on whether the leader has the latest view": a PREPARE of another view is not
// acknowledged. The replica narrows the rule further: it acknowledges only as a backup in the normal status.
TEST(VrCore, APrepareOfAnotherViewIsNotAcceptable) {
  EXPECT_TRUE(vr::acceptable_view(0, 0));
  EXPECT_TRUE(vr::acceptable_view(3, 3));
  EXPECT_FALSE(vr::acceptable_view(1, 0));
  EXPECT_FALSE(vr::acceptable_view(0, 1));
}

// The primary passes its window as the keyed quorum's rounds. Every logical client has one op in flight, so the
// window covers them all.
TEST(VrCore, WindowCoversEveryClientInFlight) {
  static_assert(vr::WINDOW >= vr::MAX_CLIENTS);
  EXPECT_GE(vr::WINDOW, vr::MAX_CLIENTS);
}

TEST(VrCore, DedupByReqNumber) {
  std::array<std::uint32_t, vr::MAX_CLIENTS> clients{};
  EXPECT_FALSE(vr::is_duplicate(clients, 0, 1));
  vr::record_client(clients, 0, 1);
  EXPECT_TRUE(vr::is_duplicate(clients, 0, 1));
  EXPECT_FALSE(vr::is_duplicate(clients, 0, 2));
}

TEST(VrCore, SummarizePercentiles) {
  std::vector<double> rtts;
  for (int value = 1; value <= 1000; ++value) {
    rtts.push_back(value);
  }
  const vr::LatencyStats stats = vr::summarize(rtts, 0.0);
  EXPECT_EQ(stats.count, 1000u);
  EXPECT_NEAR(stats.p50, 500.0, 1.0);
  EXPECT_NEAR(stats.p99, 990.0, 2.0);
  EXPECT_DOUBLE_EQ(stats.max, 1000.0);
}

TEST(VrCore, SummarizeDropsWarmup) {
  const std::vector<double> rtts(100, 5.0);
  EXPECT_EQ(vr::summarize(rtts, 0.1).count, 90u);
}

TEST(VrCoreSlowPath, NewTypesCompile) {
  static_assert(std::is_trivially_copyable_v<vr::ClientEntry>);
  static_assert(std::is_trivially_copyable_v<vr::ReorderEntry>);
  const vr::ClientEntry client_entry{};
  const vr::ReorderEntry reorder_entry{};
  EXPECT_EQ(client_entry.last_req_number, 0u);
  EXPECT_EQ(reorder_entry.op_number, 0u);
  EXPECT_EQ(vr::REORDER_BUFFER_SLOTS, 64u);
}

TEST(VrCoreSlowPath, DedupActionFourCases) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  EXPECT_EQ(vr::dedup_action(clients, 0, 1), vr::DedupAction::NEW);
  clients[0].last_req_number = 5;
  clients[0].op_number = 9;
  clients[0].committed = false;
  EXPECT_EQ(vr::dedup_action(clients, 0, 6), vr::DedupAction::NEW);
  EXPECT_EQ(vr::dedup_action(clients, 0, 4), vr::DedupAction::STALE);
  EXPECT_EQ(vr::dedup_action(clients, 0, 5), vr::DedupAction::IN_FLIGHT_REPLAY);
  clients[0].committed = true;
  EXPECT_EQ(vr::dedup_action(clients, 0, 5), vr::DedupAction::COMMITTED_REPLAY);
}

TEST(VrCoreSlowPath, DedupActionOutOfRangeClientIsNew) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  EXPECT_EQ(vr::dedup_action(clients, /*client_id=*/9999, 1), vr::DedupAction::NEW);
}

TEST(VrCoreSlowPath, OpenClientOpSetsFieldsAndClearsCommitted) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  clients[3].committed = true;
  std::memset(clients[3].cached_reply, 0xAB, vr::OP_BYTES);

  vr::open_client_op(clients, /*client_id=*/3, /*req_number=*/42, /*op_number=*/100);
  EXPECT_EQ(clients[3].last_req_number, 42u);
  EXPECT_EQ(clients[3].op_number, 100u);
  EXPECT_FALSE(clients[3].committed);
  for (const auto byte : clients[3].cached_reply) {
    EXPECT_EQ(byte, 0u);
  }
}

TEST(VrCoreSlowPath, OpenClientOpOutOfRangeIsNoOp) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  vr::open_client_op(clients, /*client_id=*/9999, 1, 1);  // should not crash.
}

TEST(VrCoreSlowPath, CommitClientReplyStashesBytesOnMatch) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  clients[1].last_req_number = 7;
  clients[1].op_number = 33;
  clients[1].committed = false;
  std::uint8_t bytes[vr::OP_BYTES];
  std::memset(bytes, 0xCD, vr::OP_BYTES);

  vr::commit_client_reply(clients, /*client_id=*/1, /*op_number=*/33, bytes);
  EXPECT_TRUE(clients[1].committed);
  for (const auto byte : clients[1].cached_reply) {
    EXPECT_EQ(byte, 0xCDu);
  }
}

TEST(VrCoreSlowPath, CommitClientReplyIsNoOpOnOpNumberMismatch) {
  std::array<vr::ClientEntry, vr::MAX_CLIENTS> clients{};
  clients[1].last_req_number = 7;
  clients[1].op_number = 33;
  std::uint8_t bytes[vr::OP_BYTES];
  std::memset(bytes, 0xEE, vr::OP_BYTES);

  vr::commit_client_reply(clients, /*client_id=*/1, /*op_number=*/99, bytes);
  EXPECT_FALSE(clients[1].committed);
  for (const auto byte : clients[1].cached_reply) {
    EXPECT_EQ(byte, 0u);
  }
}

TEST(VrCoreSlowPath, ReorderBufferInsertAndTake) {
  std::array<vr::ReorderEntry, vr::REORDER_BUFFER_SLOTS> buffer{};
  vr::VrMessage message{};
  message.type = vr::MsgType::PREPARE;
  message.op_number = 42;
  message.client_id = 7;
  message.req_number = 100;
  message.view = 1;
  message.commit_number = 9;
  std::memset(message.op, 0x5A, vr::OP_BYTES);

  EXPECT_TRUE(vr::reorder_buffer_insert(buffer, message));
  const auto taken = vr::reorder_buffer_take(buffer, 42);
  ASSERT_TRUE(taken.has_value());

  // Guarded by the ASSERT_TRUE above, which clang-tidy cannot model through the gtest macro; .value() throws anyway.
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
  const vr::ReorderEntry &got = taken.value();
  EXPECT_EQ(got.op_number, 42u);
  EXPECT_EQ(got.client_id, 7u);
  EXPECT_EQ(got.req_number, 100u);
  EXPECT_EQ(got.view, 1u);
  EXPECT_EQ(got.commit_number, 9u);
  EXPECT_EQ(got.op[0], 0x5Au);
  EXPECT_FALSE(vr::reorder_buffer_take(buffer, 42).has_value());
}

TEST(VrCoreSlowPath, ReorderBufferRejectsZeroOp) {
  std::array<vr::ReorderEntry, vr::REORDER_BUFFER_SLOTS> buffer{};
  vr::VrMessage message{};
  message.op_number = 0;
  EXPECT_FALSE(vr::reorder_buffer_insert(buffer, message));
}

TEST(VrCoreSlowPath, ReorderBufferRejectsSlotCollision) {
  std::array<vr::ReorderEntry, vr::REORDER_BUFFER_SLOTS> buffer{};
  vr::VrMessage message{};
  message.op_number = 5;
  EXPECT_TRUE(vr::reorder_buffer_insert(buffer, message));
  vr::VrMessage collision{};
  collision.op_number = 5 + vr::REORDER_BUFFER_SLOTS;  // same slot index, different op
  EXPECT_FALSE(vr::reorder_buffer_insert(buffer, collision));
  EXPECT_TRUE(vr::reorder_buffer_insert(buffer, message));  // re-insert same op is idempotent
}

TEST(VrCoreSlowPath, ReorderBufferDrainScenario) {
  std::array<vr::ReorderEntry, vr::REORDER_BUFFER_SLOTS> buffer{};
  vr::VrMessage op2{};
  op2.op_number = 2;
  vr::VrMessage op4{};
  op4.op_number = 4;
  vr::reorder_buffer_insert(buffer, op2);
  vr::reorder_buffer_insert(buffer, op4);

  EXPECT_TRUE(vr::reorder_buffer_take(buffer, 2).has_value());
  EXPECT_FALSE(vr::reorder_buffer_take(buffer, 3).has_value());
  EXPECT_TRUE(vr::reorder_buffer_take(buffer, 4).has_value());
  EXPECT_FALSE(vr::reorder_buffer_take(buffer, 4).has_value());
}

// --- multi-client (multi-node load generation) ---
// K client nodes each run `load` logical clients; node k owns the contiguous client-id range
// [client_id_base(k, load), client_id_base(k, load) + load).

TEST(VrMultiClient, ClientIdBasePartitionsByNodeIndex) {
  EXPECT_EQ(vr::client_id_base(0, 256), 0u);
  EXPECT_EQ(vr::client_id_base(1, 256), 256u);
  EXPECT_EQ(vr::client_id_base(3, 100), 300u);
}

TEST(VrMultiClient, MaxClientsCoversPartitionedIdSpace) {
  // 4 client nodes x load 256 must fit the primary's client table.
  EXPECT_GE(vr::MAX_CLIENTS, 4u * 256u);
}

TEST(VrMultiClient, DedupAndCommitWorkAtPartitionedIds) {
  std::vector<vr::ClientEntry> clients(vr::MAX_CLIENTS);
  const std::uint32_t id = vr::client_id_base(3, 256) + 17;  // an id above 256, in the range of the fourth node
  ASSERT_LT(id, vr::MAX_CLIENTS);
  EXPECT_EQ(vr::dedup_action(clients, id, 1), vr::DedupAction::NEW);
  vr::open_client_op(clients, id, 1, 42);
  EXPECT_EQ(vr::dedup_action(clients, id, 1), vr::DedupAction::IN_FLIGHT_REPLAY);
  std::uint8_t reply[vr::OP_BYTES] = {7};
  vr::commit_client_reply(clients, id, 42, reply);
  EXPECT_EQ(vr::dedup_action(clients, id, 1), vr::DedupAction::COMMITTED_REPLAY);
}

TEST(VrMultiClient, OpenClientOpPreservesClientIp) {
  std::vector<vr::ClientEntry> clients(8);
  clients[3].client = 5;
  vr::open_client_op(clients, 3, 1, 10);
  EXPECT_EQ(clients[3].client, 5);  // reply routing must survive op turnover
}

// --- the variant flags ---
// They select what the paper's programs `vr_log` and `vr_equal` added to `vr`.
#include <stdexcept>

TEST(VrFlags, DefaultsAreTheFixedWindow) {
  const test_support::CommandLine words{"eth1", "udp"};
  std::size_t first = 0;
  const auto flags = vr::parse_flags(words.words(), first);
  EXPECT_FALSE(flags.log);
  EXPECT_FALSE(flags.execute_replicas);
  EXPECT_FALSE(flags.commit_broadcast);
  EXPECT_EQ(first, 0U);
  EXPECT_FALSE(vr::backups_handle_commit(flags));
}

TEST(VrFlags, LogIsPrimaryOnly) {
  const test_support::CommandLine words{"--log", "eth1"};
  std::size_t first = 0;
  const auto flags = vr::parse_flags(words.words(), first);
  EXPECT_TRUE(vr::primary_logs(flags));
  EXPECT_FALSE(vr::backups_log_and_execute(flags));
  EXPECT_FALSE(vr::backups_handle_commit(flags));
  EXPECT_EQ(first, 1U);
}

TEST(VrFlags, EqualIsLogExecuteBroadcast) {
  const test_support::CommandLine words{"--log", "--execute-replicas", "--commit-broadcast", "eth1"};
  std::size_t first = 0;
  const auto flags = vr::parse_flags(words.words(), first);
  EXPECT_TRUE(flags.log && flags.execute_replicas && flags.commit_broadcast);
  EXPECT_TRUE(vr::primary_broadcasts_commit(flags));
  EXPECT_EQ(first, 3U);
}

TEST(VrFlags, CommitHandlerFollowsEitherFlag) {
  // A COMMIT the primary broadcasts must find a handler on the backups even when they do not execute. Executing
  // backups need the handler whether or not the primary broadcasts: the paper's `vr_equal` registered it
  // unconditionally.
  EXPECT_TRUE(vr::backups_handle_commit({.commit_broadcast = true}));
  EXPECT_TRUE(vr::backups_handle_commit({.execute_replicas = true}));
  EXPECT_FALSE(vr::backups_handle_commit({.log = true}));
}

// The primary's multicast is the default where the backend's multicast is a group, which the members alone
// receive. It is the send loop where the multicast is a broadcast, which every node and the sender's own socket
// receive and drop. `--multicast` forces the multicast and `--unicast` the loop, the control.
TEST(VrFlags, TheDefaultIsTheGroupNotTheBroadcast) {
  EXPECT_TRUE(vr::primary_multicasts(vr::Flags{}, /*multicast_is_a_group*/ true));
  EXPECT_FALSE(vr::primary_multicasts(vr::Flags{}, /*multicast_is_a_group*/ false));
  EXPECT_TRUE(vr::primary_multicasts(vr::Flags{.multicast = true}, false));
  EXPECT_FALSE(vr::primary_multicasts(vr::Flags{.unicast = true}, true));
}

// `--unicast`: the send loop on every backend, the measurement's control. `--multicast`: the multicast on every
// backend.
TEST(VrFlags, UnicastIsTheLoop) {
  const test_support::CommandLine words{"--unicast", "eth1"};
  std::size_t first = 0;
  const auto flags = vr::parse_flags(words.words(), first);
  EXPECT_TRUE(flags.unicast);
  EXPECT_FALSE(flags.multicast);
  EXPECT_FALSE(vr::primary_multicasts(flags, true));
  EXPECT_EQ(first, 1U);

  const test_support::CommandLine forced{"--multicast", "eth1"};
  first = 0;
  const auto forced_flags = vr::parse_flags(forced.words(), first);
  EXPECT_TRUE(forced_flags.multicast);
  EXPECT_TRUE(vr::primary_multicasts(forced_flags, false));
  EXPECT_EQ(first, 1U);
}

TEST(VrFlags, UnknownOptionIsRefused) {
  const test_support::CommandLine words{"--fast"};
  std::size_t first = 0;
  EXPECT_THROW(vr::parse_flags(words.words(), first), std::invalid_argument);
}

TEST(VrFlags, FlagStringIsCanonical) {
  EXPECT_EQ(vr::flag_string({}), "");
  EXPECT_EQ(vr::flag_string({.log = true}), "--log");
  EXPECT_EQ(vr::flag_string({.log = true, .execute_replicas = true, .commit_broadcast = true}),
            "--log --execute-replicas --commit-broadcast");
  EXPECT_EQ(vr::flag_string({.unicast = true}), "--unicast");
  EXPECT_EQ(vr::flag_string({.multicast = true}), "--multicast");
  EXPECT_EQ(vr::flag_string({.log = true, .execute_replicas = true, .commit_broadcast = true, .unicast = true}),
            "--log --execute-replicas --commit-broadcast --unicast");
}

// --- the core of the view change ---
// A view's primary, the client's rotation, the tail of the uncommitted log, the VR merge rule, and the tail
// collector. The collector keeps a view change's ops once their header has arrived.

TEST(VrCore, PrimaryOfAViewRotates) {
  EXPECT_EQ(vr::primary_of(0, 3), 0U);
  EXPECT_EQ(vr::primary_of(1, 3), 1U);
  EXPECT_EQ(vr::primary_of(2, 3), 2U);
  EXPECT_EQ(vr::primary_of(3, 3), 0U);
}

TEST(VrCore, NextReplicaStartsAtThePrimaryAndRotates) {
  EXPECT_EQ(vr::next_replica(0, 3, 1), 1U) << "the primary first";
  EXPECT_EQ(vr::next_replica(1, 3, 1), 2U);
  EXPECT_EQ(vr::next_replica(2, 3, 1), 0U);
  EXPECT_EQ(vr::next_replica(3, 3, 1), 1U) << "round again";
}

TEST(VrCore, UncommittedLogKeepsTheTailAndTrimsOnCommit) {
  vr::UncommittedLog log;
  for (std::uint64_t op = 5; op <= 8; ++op) {
    vr::LogEntry entry{.op_number = op, .client_id = 1, .req_number = static_cast<std::uint32_t>(op), .view = 0};
    entry.op[0] = static_cast<std::uint8_t>(op);
    EXPECT_TRUE(log.append(entry));
  }

  log.trim(6);
  const auto tail = log.tail(6, 8);
  ASSERT_EQ(tail.size(), 2U);
  EXPECT_EQ(tail[0].op_number, 7U);
  EXPECT_EQ(tail[1].op_number, 8U);
  EXPECT_EQ(tail[1].op[0], 8);

  // An op a whole window later maps to the same slot: it is refused while the slot is held, kept once it is trimmed.
  const vr::LogEntry clash{.op_number = 7 + vr::WINDOW, .client_id = 1, .req_number = 1, .view = 0};
  EXPECT_FALSE(log.append(clash)) << "op 7 still holds the slot";
  const vr::LogEntry freed{.op_number = 5 + vr::WINDOW, .client_id = 1, .req_number = 1, .view = 0};
  EXPECT_TRUE(log.append(freed)) << "op 5's slot was trimmed";

  // The lookup by op number, without a copy.
  ASSERT_NE(log.entry(7), nullptr);
  EXPECT_EQ(log.entry(7)->op[0], 7);
  EXPECT_EQ(log.entry(6), nullptr) << "trimmed";
  EXPECT_EQ(log.entry(9), nullptr) << "never appended";

  // A trim never walks back (the commit point is monotonic) and never walks the ring. It visits the ops between the
  // last commit point it trimmed and the new one.
  log.trim(4);
  EXPECT_NE(log.entry(7), nullptr) << "a lower commit point trims nothing";
  EXPECT_EQ(log.trimmed_to(), 6U);
  log.trim(8);
  EXPECT_EQ(log.entry(7), nullptr);
  EXPECT_EQ(log.entry(8), nullptr);
  EXPECT_EQ(log.trimmed_to(), 8U);
}

TEST(VrCore, ChooseLogTakesTheLargestLastNormalViewThenTheLargestOp) {
  const std::array<vr::DoViewChange, 3> heard{
      {{.replica = 0, .view = 1, .last_normal_view = 0, .op_number = 9, .commit_number = 4},
       {.replica = 1, .view = 1, .last_normal_view = 1, .op_number = 5, .commit_number = 4},
       {.replica = 2, .view = 1, .last_normal_view = 1, .op_number = 7, .commit_number = 4}}};
  EXPECT_EQ(vr::choose_log(heard), 2U);

  const std::array<vr::DoViewChange, 2> tie{
      {{.replica = 0, .view = 1, .last_normal_view = 1, .op_number = 7, .commit_number = 4},
       {.replica = 1, .view = 1, .last_normal_view = 1, .op_number = 7, .commit_number = 4}}};
  EXPECT_EQ(vr::choose_log(tie), 0U) << "the first such sender on a tie";
}

// An op before its header waits for nothing: it is dropped. An op of another view is dropped. The ops of the
// header's view are kept, and the collection completes when every op from commit+1 to op_number is in.
TEST(VrCore, AnOpBeforeItsHeaderWaitsAndAnotherViewsIsDropped) {
  vr::TailCollector collector;
  vr::VrMessage op7{};
  op7.type = vr::MsgType::DO_VIEW_CHANGE_OP;
  op7.view = 1;
  op7.op_number = 7;
  EXPECT_FALSE(collector.offer(0, op7)) << "no header yet";

  collector.open(0, 1, 8, 6);
  vr::VrMessage other = op7;
  other.view = 2;
  EXPECT_FALSE(collector.offer(0, other)) << "another view's op";
  EXPECT_TRUE(collector.offer(0, op7));
  EXPECT_FALSE(collector.complete(0));

  vr::VrMessage op8 = op7;
  op8.op_number = 8;
  EXPECT_TRUE(collector.offer(0, op8));
  EXPECT_TRUE(collector.complete(0));
  const auto tail = collector.tail(0);
  ASSERT_EQ(tail.size(), 2U);
  EXPECT_EQ(tail[0].op_number, 7U);
  EXPECT_EQ(tail[1].op_number, 8U);

  EXPECT_TRUE(collector.offer(0, op8)) << "a repeat is kept once";
  EXPECT_EQ(collector.tail(0).size(), 2U);
}

// The PREPARE_OK quorum is keyed by the view above the op number. A key of the op number alone is not enough: a
// view change can drop a replica's log above the merged top. The op number issued again would then meet the stale
// round's votes. A later view gives a greater key for any op: it claims the entry, and the stale votes are late
// votes. The op still picks the entry (the window as the rounds).
TEST(VrCore, APrepareOkKeyOrdersViewsAboveOpsAndKeepsTheOpsEntry) {
  EXPECT_GT(vr::prepare_ok_key(1, 5), vr::prepare_ok_key(0, 1'000'000'000ULL));
  EXPECT_GT(vr::prepare_ok_key(3, 7), vr::prepare_ok_key(3, 6));
  EXPECT_EQ(vr::prepare_ok_key(2, 70) % vr::WINDOW, 70 % vr::WINDOW);
  EXPECT_EQ(vr::prepare_ok_key(9, 4097) % vr::WINDOW, 4097 % vr::WINDOW);
  EXPECT_EQ(vr::prepare_ok_key(0, 0), 0U);
}

namespace {
/** Whether two messages are the same bytes on the wire (the struct is packed: no padding to differ in). */
bool same_bytes(const vr::VrMessage &left, const vr::VrMessage &right) {
  return std::memcmp(&left, &right, sizeof(vr::VrMessage)) == 0;
}

/** A payload with no zero byte, so a factory that drops it or shifts it shows. */
std::array<std::uint8_t, vr::OP_BYTES> patterned_payload() {
  std::array<std::uint8_t, vr::OP_BYTES> payload{};
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<std::uint8_t>(i + 1);
  }
  return payload;
}
}  // namespace

// Each kind of message has one function that builds it. Its bytes are those of a zeroed message with the kind's
// fields set one by one, which is what goes on the wire.
TEST(VrMessages, AKindWithoutAPayloadIsItsFieldsAndZeros) {
  vr::VrMessage commit{};
  commit.type = vr::MsgType::COMMIT;
  commit.view = 3;
  commit.op_number = 41;
  commit.commit_number = 41;
  EXPECT_TRUE(same_bytes(vr::commit_message(3, 41), commit));

  vr::VrMessage reply{};
  reply.type = vr::MsgType::REPLY;
  reply.view = 3;
  reply.op_number = 42;
  reply.commit_number = 41;
  reply.client_id = 7;
  reply.req_number = 9;
  EXPECT_TRUE(same_bytes(vr::reply_message(3, 42, 41, 7, 9), reply));

  vr::VrMessage prepare_ok{};
  prepare_ok.type = vr::MsgType::PREPARE_OK;
  prepare_ok.view = 3;
  prepare_ok.op_number = 42;
  EXPECT_TRUE(same_bytes(vr::prepare_ok_message(3, 42), prepare_ok));

  vr::VrMessage start_view_change{};
  start_view_change.type = vr::MsgType::START_VIEW_CHANGE;
  start_view_change.view = 4;
  EXPECT_TRUE(same_bytes(vr::start_view_change_message(4), start_view_change));

  vr::VrMessage do_view_change{};
  do_view_change.type = vr::MsgType::DO_VIEW_CHANGE;
  do_view_change.view = 4;
  do_view_change.last_normal_view = 3;
  do_view_change.op_number = 42;
  do_view_change.commit_number = 41;
  EXPECT_TRUE(same_bytes(vr::do_view_change_message(4, 3, 42, 41), do_view_change));

  vr::VrMessage start_view{};
  start_view.type = vr::MsgType::START_VIEW;
  start_view.view = 4;
  start_view.op_number = 42;
  start_view.commit_number = 41;
  EXPECT_TRUE(same_bytes(vr::start_view_message(4, 42, 41), start_view));

  vr::VrMessage get_state{};
  get_state.type = vr::MsgType::GET_STATE;
  get_state.view = 4;
  get_state.op_number = 40;
  get_state.commit_number = 41;
  EXPECT_TRUE(same_bytes(vr::get_state_message(4, 40, 41), get_state));
}

TEST(VrMessages, AKindWithAPayloadCarriesItByteForByte) {
  const std::array<std::uint8_t, vr::OP_BYTES> payload = patterned_payload();

  vr::VrMessage prepare{};
  prepare.type = vr::MsgType::PREPARE;
  prepare.view = 3;
  prepare.op_number = 42;
  prepare.commit_number = 41;
  prepare.client_id = 7;
  prepare.req_number = 9;
  std::memcpy(prepare.op, payload.data(), vr::OP_BYTES);
  EXPECT_TRUE(same_bytes(vr::prepare_message(3, 42, 41, 7, 9, payload.data()), prepare));

  vr::VrMessage new_state_op{};
  new_state_op.type = vr::MsgType::NEW_STATE_OP;
  new_state_op.view = 4;
  new_state_op.op_number = 40;
  new_state_op.client_id = 7;
  new_state_op.req_number = 9;
  std::memcpy(new_state_op.op, payload.data(), vr::OP_BYTES);
  EXPECT_TRUE(same_bytes(vr::new_state_op_message(4, 40, 7, 9, payload.data()), new_state_op));
}
