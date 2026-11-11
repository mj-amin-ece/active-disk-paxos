#include "backends/backend.h"
#include "counting_new.h"
#include "engine_access.h"
#include "frames.h"
#include "privilege.h"
#include "probe_backend.h"
#include "runtime/actions/routine_table.h"
#include "runtime/loop.h"
#include "runtime/registers/engine.h"
#include "runtime/registers/message.h"
#include "runtime/registers/register.h"
#include "system/cluster.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using namespace commpass;
using namespace register_test;

namespace {

constexpr std::size_t VALUE_SIZE = 2;
constexpr auto DEADLINE = std::chrono::milliseconds(50);

/** A payload type of the tests' own, for a routine that runs inside the loop's poll. */
struct Probe {
  std::uint64_t value;
};

/**
 * ProbeBackend that answers the request it just captured, on the next receive
 * pump the engine performs. This is the only way to hand the client a reply
 * carrying the batch's own op_id. The id is picked inside begin_batch and is
 * first observable on the wire, so the reply is built from the captured
 * request rather than from a guess.
 *
 * `perturb` breaks exactly one field of that mirrored reply, which is how the
 * stale-reply gates are exercised without any timing luck.
 */
class ReplyingBackend : public ProbeBackend {
 public:
  enum class Perturb : std::uint8_t {
    NONE,
    OP_ID,   ///< a reply to a batch that already finished
    REG_ID,  ///< a reply about another (existing) register
    KIND,    ///< a CAS_REPLY answering a posted READ
  };

  net::Position peer;
  bool reply{false};

  /** A captured request is answered only once this long has passed since its capture (a slow replica). */
  std::chrono::microseconds reply_after{0};
  std::chrono::steady_clock::time_point captured_at;
  Perturb perturb{Perturb::NONE};

  /** The rig's other register, for the REG_ID perturbation (an existing register, not a fabricated id). */
  std::uint16_t other_reg_id{0};
  std::array<std::uint8_t, VALUE_SIZE> payload{0xab, 0xcd};

  /** A payload per register id, for the tests with two batches in flight; `payload` otherwise. */
  std::map<std::uint16_t, std::array<std::uint8_t, VALUE_SIZE>> payload_of;
  registers::RegisterHeader captured{};

  /** Every request sent, oldest first; `answer_last_first` answers them from the back, one per poll. */
  std::deque<std::vector<std::uint8_t>> captured_requests;
  bool answer_last_first{false};

  /** Deliver the reply with its packet cut one byte short of the body its header promises. */
  bool truncate_reply{false};

  /** Deliver one Probe frame from the peer at the next poll (a routine of the test's own runs inside the poll). */
  bool inject_probe{false};
  std::array<std::uint8_t, 64> probe_scratch{};

  /** Deliver one ERROR frame from this position at the next poll, naming the last captured request's register and op.
   */
  std::optional<net::Position> error_from;

  void inject_error_from(net::Position from) { error_from = from; }

  /** A frame of `kind` naming no register and no op, from the peer, at the next poll: a frame of any kind is life. */
  std::optional<registers::MsgType> bare_frame_kind;

  /** Answer the next captured PROBE with a PROBE_ACK from the peer at the next poll. */
  bool answer_probe{false};

  /** The kind of the last request captured. */
  [[nodiscard]] registers::MsgType last_kind() const { return header_of(last_sent).type; }

  /** When each captured request went out: the spacing of the retransmissions. */
  std::vector<std::chrono::steady_clock::time_point> captured_times;

  bool transmit(net::Position destination, net::Packet<mem::ViewBuffer> &packet) override {
    const bool sent = ProbeBackend::transmit(destination, packet);
    captured_requests.push_back(last_sent);
    captured_times.push_back(std::chrono::steady_clock::now());

    // A slow replica answers a request `reply_after` after it first arrived: a retransmission of the same op does
    // not restart its clock.
    if (last_sent.size() >= sizeof(registers::RegisterHeader) && header_of(last_sent).op_id != last_op_id) {
      last_op_id = header_of(last_sent).op_id;
      captured_at = std::chrono::steady_clock::now();
    }

    return sent;
  }

  std::uint64_t last_op_id{0};

  std::size_t poll(std::size_t /*unused*/, backends::FrameSink &sink) override {
    // A frame the test injected comes first, one a poll: a Probe, a bare frame, an ERROR or a PROBE_ACK.
    if (inject_probe && peer.known()) {
      inject_probe = false;
      auto probe = test_support::frame_of<Probe>(probe_scratch, sizeof(Probe), peer);
      sink(probe);
      return 1;
    }

    if (bare_frame_kind.has_value() && peer.known()) {
      Wire frame(*bare_frame_kind, 0, 0, 0, {});
      bare_frame_kind.reset();
      auto packet = frame.packet();
      net::Frame<> message(peer, packet);
      sink(message);
      return 1;
    }

    if (error_from.has_value() && !captured_requests.empty()) {
      const net::Position from = *error_from;
      error_from.reset();
      const registers::RegisterHeader request = header_of(captured_requests.back());
      Wire frame(registers::MsgType::ERROR, request.reg_id, request.op_id, VALUE_SIZE, {});
      auto packet = frame.packet();
      net::Frame<> message(from, packet);
      sink(message);
      return 1;
    }

    if (answer_probe && peer.known() && last_sent.size() >= sizeof(registers::RegisterHeader)
        && header_of(last_sent).type == registers::MsgType::PROBE) {
      answer_probe = false;
      Wire frame(registers::MsgType::PROBE_ACK, 0, 0, 0, {});
      auto packet = frame.packet();
      net::Frame<> message(peer, packet);
      sink(message);
      return 1;
    }

    // From here on, the reply to a captured request: only when the test asked for one, and not before a slow
    // replica's delay.
    if (!reply || !peer.known()) {
      return 0;
    }
    if (reply_after.count() > 0 && std::chrono::steady_clock::now() - captured_at < reply_after) {
      return 0;  // the slow replica has not answered yet
    }

    // The request to answer: the newest one not yet answered when the test answers from the back, else the last sent.
    std::vector<std::uint8_t> request;
    if (answer_last_first) {
      if (captured_requests.empty()) {
        return 0;
      }
      request = captured_requests.back();
      captured_requests.pop_back();
    } else {
      request = last_sent;
    }
    if (request.size() < sizeof(registers::RegisterHeader)) {
      return 0;
    }

    // The reply mirrors the request, with at most one field broken by `perturb`.
    captured = header_of(request);
    const auto type = perturb == Perturb::KIND ? registers::MsgType::CAS_REPLY : registers::MsgType::READ_REPLY;
    const auto reg_id = perturb == Perturb::REG_ID ? other_reg_id : captured.reg_id;
    const auto op_id = perturb == Perturb::OP_ID ? captured.op_id + 1000 : captured.op_id;
    const auto found = payload_of.find(captured.reg_id);
    Wire frame(type, reg_id, op_id, 0, found == payload_of.end() ? payload : found->second);
    auto packet = frame.packet();

    if (truncate_reply) {
      // The header says VALUE_SIZE bytes follow; the packet ends before the last of them.
      net::Packet<mem::ViewBuffer> short_packet(
          mem::ViewBuffer(packet.buffer().data(),
                          packet.header_bytes() + sizeof(registers::RegisterHeader) + VALUE_SIZE - 1),
          packet.header_bytes());
      net::Frame<> message(peer, short_packet);
      sink(message);
      return 1;
    }

    net::Frame<> message(peer, packet);
    sink(message);
    return 1;
  }
};

/**
 * One engine with a single fabricated peer: two replicas, so every test has
 * exactly one local rank and one rank that only answers when the backend is
 * told to. A second register exists so a reply can name a valid-but-wrong
 * register id (a reply for an unknown id is dropped before the batch gates).
 */
struct Rig {
  system::Cluster cluster{std::string("lo")};
  ReplyingBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg_id{};

  /** The rig's second register (the backend's `other_reg_id`). */
  std::uint16_t reg_b{};

  Rig() {
    // The peer is position 0, a CLIENT-role stranger position 1, self (127.0.0.1) position 2. The stranger is a member
    // that hosts no replica, so the replica ranks stay two. The tests of an ERROR from another position need a
    // position the batch posted nothing to.
    test_support::assign_positions(
        cluster,
        {{.name = "peer-0", .ip = "10.1.2.3"}, {.name = "stranger", .ip = "10.1.2.4", .role = system::Role::CLIENT}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "peer-0"));
    cluster.add_remote(test_support::make_remote({.name = "stranger", .ip = "10.1.2.4", .role = system::Role::CLIENT}));
    backend.peer = cluster.position("peer-0");

    engine.emplace(&backend, cluster, loop);
    reg_id = engine->create("slot", VALUE_SIZE, {});
    reg_b = engine->create("other", VALUE_SIZE, {});
    backend.other_reg_id = reg_b;
  }

  [[nodiscard]] registers::Register<std::uint16_t> reg() { return {*engine, reg_id}; }

  /** A register with options of the test's choosing: the retransmission and the give-up bound. */
  [[nodiscard]] registers::Register<std::uint16_t> reg_with(const std::string &name,
                                                            const registers::RegisterOptions &options) {
    return {*engine, engine->create(name, VALUE_SIZE, options)};
  }

  [[nodiscard]] std::size_t self() const { return engine->self(); }

  /** The only other rank of a two-replica cluster. */
  [[nodiscard]] std::size_t peer_rank() const { return 1 - engine->self(); }

  /** The loop stepped for `budget`: the timers and the backend's replies run. */
  void pump(std::chrono::milliseconds budget) {
    const auto until = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < until) {
      (void) loop.step(std::chrono::milliseconds(1));
    }
  }
};

}  // namespace

TEST(RegisterBatch, OneOpPerRankEnforced) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  auto batch = reg.batch();
  batch.read(rig.peer_rank());

  // Same rank twice, in any combination of kinds: the rank's operand slot
  // and its result slot are single-valued by construction.
  EXPECT_THROW(batch.read(rig.peer_rank()), commpass::LogicError);
  EXPECT_THROW(batch.write(rig.peer_rank(), 1), commpass::LogicError);
  try {
    batch.cas(rig.peer_rank(), 1, 2);
    FAIL() << "a second operation for the same rank must be refused";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::BATCH_STATE);
  }
}

// The engine's peer tables are keyed by position. The cluster numbers the
// peers from the list, and a reply resolves to its sender's rank through that
// number, whatever else the process built before.
TEST(RegisterBatch, PeerTablesAreKeyedByPosition) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  ASSERT_EQ(rig.cluster.remotes().size(), 2U);  // the replica peer and the CLIENT-role stranger
  EXPECT_EQ(rig.cluster.remotes().front().position(), net::Position{0});
  EXPECT_EQ(rig.cluster.position("stranger"), net::Position{1});
  EXPECT_EQ(rig.cluster.self(), net::Position{2});

  auto reg = rig.reg();
  ASSERT_EQ(reg.replicas(), 2U);  // a CLIENT hosts no replica

  // The peer's reply still resolves to the peer's rank.
  rig.backend.reply = true;
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  EXPECT_TRUE(batch.await(1, DEADLINE));
  EXPECT_TRUE(batch.ok(rig.peer_rank()));
}

// Two batches in flight, their replies in the other order: each completes with
// its own result, and neither's reply counts for the other.
TEST(RegisterBatch, TwoBatchesInFlightCompleteIndependently) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  rig.backend.reply = true;
  rig.backend.answer_last_first = true;
  rig.backend.payload_of[rig.reg_id] = {0x22, 0x22};
  rig.backend.payload_of[rig.reg_b] = {0x11, 0x11};

  const auto first = rig.engine->begin_batch(rig.reg_id);
  const auto second = rig.engine->begin_batch(rig.reg_b);
  rig.engine->batch_read(first, rig.peer_rank());
  rig.engine->batch_read(second, rig.peer_rank());

  int done = 0;
  const auto on_done = [&](bool succeeded) {
    EXPECT_TRUE(succeeded);
    if (++done == 2) {
      rig.loop.stop();
    }
  };
  rig.engine->batch_await_async(first, 1, on_done, std::chrono::milliseconds(500));
  rig.engine->batch_await_async(second, 1, on_done, std::chrono::milliseconds(500));
  rig.loop.run();
  ASSERT_EQ(done, 2);

  std::array<std::uint8_t, VALUE_SIZE> first_value{};
  std::array<std::uint8_t, VALUE_SIZE> second_value{};
  rig.engine->batch_value(first, rig.peer_rank(), first_value.data());
  rig.engine->batch_value(second, rig.peer_rank(), second_value.data());
  EXPECT_EQ(first_value, (std::array<std::uint8_t, VALUE_SIZE>{0x22, 0x22}));
  EXPECT_EQ(second_value, (std::array<std::uint8_t, VALUE_SIZE>{0x11, 0x11}));

  rig.engine->end_batch(first);
  rig.engine->end_batch(second);
}

// A blocking await is the loop's step, so the instance's timers keep running
// while it waits. The cron must have run during the await: an await that did
// not step would leave it at zero. How many times it ran is the machine's
// business. A count of periods would be a wall-clock bound, and a sanitizer
// run under load can see a single tick.
TEST(RegisterBatch, AwaitDrivesTheLoop) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  int ticks = 0;
  (void) rig.loop.cron(std::chrono::milliseconds(5), async::Policy::LOW_POWER, [&] { ++ticks; });
  const auto generation = rig.engine->begin_batch(rig.reg_id);
  rig.engine->batch_read(generation, rig.peer_rank());

  const auto before = std::chrono::steady_clock::now();
  EXPECT_FALSE(rig.engine->batch_await(generation, 1, std::chrono::milliseconds(50)));  // nobody answers: the deadline
  EXPECT_GE(std::chrono::steady_clock::now() - before, std::chrono::milliseconds(50))
      << "the await returns no earlier than its deadline";
  EXPECT_GE(ticks, 1) << "the await is the loop's step: the cron ran meanwhile";
  rig.engine->end_batch(generation);
}

// The engine's half of the re-entry rule: an await inside a routine, a timer
// or a posted task is a re-entered step and throws `LogicError` (`reentrant-step`).
TEST(RegisterBatch, AnAwaitInsideARoutineIsRefusedByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  std::optional<ErrorCode> code;
  rig.loop.post([&] {
    const auto generation = rig.engine->begin_batch(rig.reg_id);
    rig.engine->batch_read(generation, rig.peer_rank());

    try {
      (void) rig.engine->batch_await(generation, 1, std::chrono::milliseconds(10));
    } catch (const LogicError &error) {
      code = error.code();
    }

    rig.engine->end_batch(generation);
    rig.loop.stop();
  });

  rig.loop.run();
  EXPECT_EQ(code, ErrorCode::REENTRANT_STEP);
}

// The same from a routine the loop's poll dispatches: an action callback that
// issues a blocking register operation. The step from a routine must be
// refused as the one from a posted task is.
TEST(RegisterBatch, AnAwaitInsideADispatchedRoutineIsRefusedByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  std::optional<ErrorCode> code;
  int ran = 0;
  rig.loop.routines().register_receive<Probe>(std::true_type{}, [&](net::Position, Probe &) {
    ++ran;
    const auto generation = rig.engine->begin_batch(rig.reg_id);
    rig.engine->batch_read(generation, rig.peer_rank());

    try {
      (void) rig.engine->batch_await(generation, 1, std::chrono::milliseconds(10));
    } catch (const LogicError &error) {
      code = error.code();
    }

    rig.engine->end_batch(generation);
    rig.loop.stop();
  });

  rig.backend.inject_probe = true;
  rig.loop.run();
  EXPECT_EQ(ran, 1);
  EXPECT_EQ(code, ErrorCode::REENTRANT_STEP);
}

TEST(RegisterBatch, OnCompleteRunsOnTheLoopThreadAtTheKthSuccess) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  const auto generation = rig.engine->begin_batch(rig.reg_id);
  rig.engine->batch_read(generation, rig.peer_rank());
  rig.backend.reply = true;

  std::optional<bool> outcome;
  std::thread::id ran_on;
  rig.engine->batch_await_async(
      generation, 1,
      [&](bool succeeded) {
        outcome = succeeded;
        ran_on = std::this_thread::get_id();
        rig.loop.stop();
      },
      std::chrono::milliseconds(500));

  rig.loop.run();
  EXPECT_EQ(outcome, true);
  EXPECT_EQ(ran_on, std::this_thread::get_id());
  rig.engine->end_batch(generation);
}

// A batch abandoned while it waits (its handle died) stops its timers and
// never completes; its late reply is a stale one, counted.
TEST(RegisterBatch, AnAbandonedBatchStopsItsTimersAndDropsItsLateReply) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  const auto generation = rig.engine->begin_batch(rig.reg_id);
  rig.engine->batch_read(generation, rig.peer_rank());
  bool completed = false;
  rig.engine->batch_await_async(generation, 1, [&](bool) { completed = true; }, std::chrono::milliseconds(500));

  rig.engine->end_batch(generation);  // the handle went out of scope before the reply
  rig.backend.reply = true;
  const auto give_up = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
  while (std::chrono::steady_clock::now() < give_up) {
    (void) rig.loop.step(std::chrono::milliseconds(10));
  }

  EXPECT_FALSE(completed);
  EXPECT_GE(rig.engine->stale_replies(), 1U);
}

TEST(RegisterBatch, RankOutOfRangeThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  ASSERT_EQ(reg.replicas(), 2U);
  auto batch = reg.batch();

  EXPECT_THROW(batch.read(reg.replicas()), commpass::LogicError);
  EXPECT_THROW(batch.write(reg.replicas() + 7, 1), commpass::LogicError);
  EXPECT_THROW(batch.cas(reg.replicas(), 1, 2), commpass::LogicError);
}

// The self op needs no wire at all; the peer op needs a reply carrying the
// batch's own op_id, which only the batch's first send makes observable.
TEST(RegisterBatch, AwaitCountsSynthesizedReplies) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();

  // 1. Nobody answers: the self op alone cannot reach two successes.
  {
    auto batch = reg.batch();
    batch.read(rig.self());
    batch.read(rig.peer_rank());
    EXPECT_FALSE(batch.await(2, DEADLINE));
    EXPECT_TRUE(batch.ok(rig.self()));
    EXPECT_FALSE(batch.ok(rig.peer_rank()));
  }

  // The peer really was asked, with this batch's op_id.
  ASSERT_GE(rig.backend.sends, 1U);
  const auto request = header_of(rig.backend.last_sent);
  EXPECT_EQ(request.type, registers::MsgType::READ);
  EXPECT_EQ(request.reg_id, rig.reg_id);
  EXPECT_NE(request.op_id, 0U);

  // 2. A local write, then a local read of what it wrote: both complete
  //    inline, with no backend involvement whatsoever.
  const auto sends_before = rig.backend.sends;
  {
    auto batch = reg.batch();
    batch.write(rig.self(), 0x1234);
    EXPECT_TRUE(batch.await(1, DEADLINE));
  }
  {
    auto batch = reg.batch();
    batch.read(rig.self());
    EXPECT_TRUE(batch.await(1, DEADLINE));
    EXPECT_EQ(batch.value(rig.self()), 0x1234U);
  }
  EXPECT_EQ(rig.backend.sends, sends_before) << "self ops must not touch the wire";

  // 3. The peer answers the request it was sent: the reply's bytes land in
  //    that rank's result slot.
  rig.backend.reply = true;
  {
    auto batch = reg.batch();
    batch.read(rig.peer_rank());
    ASSERT_TRUE(batch.await(1, DEADLINE));
    EXPECT_TRUE(batch.ok(rig.peer_rank()));
    EXPECT_EQ(batch.value(rig.peer_rank()), 0xcdabU);  // little-endian {0xab, 0xcd}
  }

  // The op id's counter sits above the batch index's bits: three batches later, three counts later.
  const auto counter_of = [](std::uint64_t op_id) {
    return op_id >> registers::Engine::BATCH_INDEX_BITS;  // the bits above the batch index
  };
  EXPECT_EQ(counter_of(rig.backend.captured.op_id), counter_of(request.op_id) + 3) << "every batch takes a fresh op_id";
}

// A success count that is already satisfied must not swallow the operations
// the caller queued. Self ops execute at queue time, so `write(self);
// write(peer); await(1)` reaches the await with k already met. An await that
// stopped there would never let the peer's write leave the node. The one-sided plane posts every
// queued op before it decides anything; the message plane matches it. This is
// what lets a quorum algorithm above write to n replicas and wait for a
// majority: the remaining replicas still receive the write.
TEST(RegisterBatch, AwaitIssuesEveryQueuedRemoteOp) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  ASSERT_EQ(rig.backend.sends, 0U);

  std::uint64_t first_op_id = 0;
  {
    auto batch = reg.batch();
    batch.write(rig.self(), 0x4321);
    batch.write(rig.peer_rank(), 0x4321);
    EXPECT_TRUE(batch.await(1, DEADLINE)) << "the self op alone already satisfies k = 1";
    EXPECT_TRUE(batch.ok(rig.self()));
    EXPECT_FALSE(batch.ok(rig.peer_rank())) << "nobody answers through this backend";
  }

  // Exactly one: issued once, and not retransmitted, since the await returned
  // as soon as the count was met.
  ASSERT_EQ(rig.backend.sends, 1U) << "the peer's write must have been issued";
  const auto sent = header_of(rig.backend.last_sent);
  EXPECT_EQ(sent.type, registers::MsgType::WRITE);
  EXPECT_EQ(sent.reg_id, rig.reg_id);
  EXPECT_EQ(sent.value_bytes, VALUE_SIZE);
  ASSERT_EQ(rig.backend.last_sent.size(), sizeof(registers::RegisterHeader) + VALUE_SIZE);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], 0x21);  // little-endian 0x4321
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader) + 1], 0x43);
  first_op_id = sent.op_id;

  // The frame really belongs to the batch that issued it: a second such batch
  // sends its own, under a fresh op id.
  {
    auto batch = reg.batch();
    batch.read(rig.self());
    batch.cas(rig.peer_rank(), 0x4321, 0x8765);
    EXPECT_TRUE(batch.await(1, DEADLINE));
  }
  ASSERT_EQ(rig.backend.sends, 2U);
  const auto second = header_of(rig.backend.last_sent);
  EXPECT_EQ(second.type, registers::MsgType::CAS);
  EXPECT_EQ(second.value_bytes, 2 * VALUE_SIZE) << "a cas carries expected||desired";
  EXPECT_GT(second.op_id, first_op_id);
}

// An await can never be satisfied by fewer operations than it demands. The
// engine says so at once instead of blocking to the deadline (or, without one,
// forever) and reporting a timeout that looks like a slow peer.
TEST(RegisterBatch, AwaitBeyondQueuedOpsThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  {
    auto batch = reg.batch();
    batch.read(rig.self());
    try {
      (void) batch.await(5);
      FAIL() << "an await asking for more successes than the batch has operations must be refused";
    } catch (const commpass::LogicError &error) {
      EXPECT_EQ(error.code(), commpass::ErrorCode::BATCH_STATE);
    }
  }

  // The refusal closed the batch: the engine is usable again.
  auto batch = reg.batch();
  batch.read(rig.self());
  EXPECT_TRUE(batch.await(1, DEADLINE));
}

// A handle whose T is not the size the register was created with would make
// every batch_value copy the wrong number of bytes. It would over-read the
// results buffer, or leave half the value behind. This is only reachable by
// building a registers::Register by hand: create_register<T> always passes
// sizeof(T).
TEST(RegisterBatch, MisSizedRegisterHandleThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  ASSERT_EQ(VALUE_SIZE, sizeof(std::uint16_t));
  try {
    (void) registers::Register<std::uint8_t>(*rig.engine, rig.reg_id);
    FAIL() << "a 1-byte handle over a 2-byte register must be refused";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_USE);
  }

  // The correctly-sized handle over the very same register still works.
  EXPECT_NO_THROW((void) rig.reg());
}

// The batch state is engine-global, so a Batch handle that no longer owns it
// must not reach the batch that is open now. The generation stamp refuses it.
// Without the stamp a stale handle could queue operations into somebody
// else's batch. That batch may be over a register of a different value size,
// where the engine copies value_size bytes out of a smaller argument.
// The results, by contrast, must stay readable after the await that closed the
// batch: that is where a quorum round harvests them.
TEST(RegisterBatch, StaleBatchHandleThrows) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();

  // (a) An awaited handle: results yes, new operations no.
  auto awaited = reg.batch();
  awaited.write(rig.self(), 0x2468);
  ASSERT_TRUE(awaited.await(1, DEADLINE));
  EXPECT_TRUE(awaited.ok(rig.self())) << "an awaited batch's results stay readable";
  EXPECT_EQ(awaited.value(rig.self()), 0U) << "a write leaves the result slot zero";

  try {
    awaited.read(rig.peer_rank());
    FAIL() << "queueing into an awaited batch must be refused";
  } catch (const std::runtime_error &error) {
    // Its own batch, merely over: closed, not stale.
    EXPECT_NE(std::string(error.what()).find("register batch is closed"), std::string::npos) << "got: " << error.what();
  }
  EXPECT_THROW(awaited.write(rig.peer_rank(), 1), commpass::LogicError);
  EXPECT_THROW(awaited.cas(rig.peer_rank(), 1, 2), commpass::LogicError);
  EXPECT_THROW((void) awaited.await(1), commpass::LogicError) << "and it cannot be awaited twice";

  // (b) A second handle to the same register opens the next batch. The closed
  //     one keeps its results readable for as long as its handle lives, and
  //     still takes no operation.
  auto other_handle = rig.reg();
  auto live = other_handle.batch();
  for (const auto &attempt : {std::string("write"), std::string("cas"), std::string("read")}) {
    try {
      if (attempt == "write") {
        awaited.write(rig.self(), 0x1111);
      } else if (attempt == "cas") {
        awaited.cas(rig.self(), 0x1111, 0x2222);
      } else {
        awaited.read(rig.self());
      }
      FAIL() << "a closed handle must not queue into the live batch (" << attempt << ")";
    } catch (const commpass::LogicError &error) {
      EXPECT_EQ(error.code(), commpass::ErrorCode::BATCH_STATE) << attempt;
    }
  }

  EXPECT_TRUE(awaited.ok(rig.self())) << "a closed batch's results live as long as its handle";
  EXPECT_EQ(awaited.value(rig.self()), 0U);

  // The live batch never saw any of it: this rank is still free, which it
  // would not be had one of those calls landed.
  live.write(rig.self(), 0x1357);
  EXPECT_TRUE(live.await(1, DEADLINE));
  EXPECT_TRUE(live.ok(rig.self()));
  auto check = reg.batch();
  check.read(rig.self());
  ASSERT_TRUE(check.await(1, DEADLINE));
  EXPECT_EQ(check.value(rig.self()), 0x1357U) << "the live batch's write, not the closed handle's";
}

// A moved-from Batch keeps a sentinel generation the engine never issues, so
// every call on it throws. Its destructor cannot abandon the batch its
// destination still owns.
TEST(RegisterBatch, MovedFromBatchHandleIsInert) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();

  auto source = reg.batch();
  auto moved = std::move(source);
  moved.read(rig.self());

  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the point of the test
  try {
    source.read(rig.peer_rank());
    FAIL() << "a moved-from batch handle must queue nothing";
  } catch (const std::runtime_error &error) {
    EXPECT_NE(std::string(error.what()).find("register batch handle is stale"), std::string::npos)
        << "got: " << error.what();
  }
  EXPECT_THROW(source.write(rig.peer_rank(), 1), commpass::LogicError);
  EXPECT_THROW(source.cas(rig.peer_rank(), 1, 2), commpass::LogicError);
  EXPECT_THROW((void) source.ok(rig.self()), commpass::LogicError);
  EXPECT_THROW((void) source.value(rig.self()), commpass::LogicError);
  EXPECT_THROW((void) source.await(1), commpass::LogicError);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // The destination is untouched by the refusals: rank self still carries only
  // the read it queued before the move.
  ASSERT_TRUE(moved.await(1, DEADLINE));
  EXPECT_TRUE(moved.ok(rig.self()));

  // A moved-from handle going out of scope must not end its destination's
  // batch: `donor` is destroyed while `live` is still open and usable.
  std::optional<registers::Batch<std::uint16_t>> live;
  {
    auto donor = reg.batch();
    live.emplace(std::move(donor));
  }
  live->read(rig.self());
  EXPECT_TRUE(live->await(1, DEADLINE)) << "the donor's destructor must not have abandoned this batch";
}

// A replica's reply cache matches a request by op id and register, not by
// kind. The client is what tells a reply's kind from its request's: a
// CAS_REPLY must never satisfy a posted READ. Neither must a reply for another
// register, nor one for a batch that already finished.
TEST(RegisterBatch, StaleReplyIsIgnored) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  rig.backend.reply = true;

  for (const auto perturb :
       {ReplyingBackend::Perturb::OP_ID, ReplyingBackend::Perturb::REG_ID, ReplyingBackend::Perturb::KIND}) {
    rig.backend.perturb = perturb;
    auto batch = reg.batch();
    batch.read(rig.peer_rank());
    EXPECT_FALSE(batch.await(1, DEADLINE)) << "perturbation " << static_cast<int>(perturb);
    EXPECT_FALSE(batch.ok(rig.peer_rank())) << "perturbation " << static_cast<int>(perturb);
  }

  // The unperturbed reply, through the very same rig, still counts. So the
  // failures above are the gates, not a broken harness.
  rig.backend.perturb = ReplyingBackend::Perturb::NONE;
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  EXPECT_TRUE(batch.await(1, DEADLINE));
}

// A batch that still needs a replica marked unreachable throws `EnvironmentError` (`peer-unreachable`) at issue,
// not at its deadline. It sends that replica nothing.
TEST(RegisterBatch, AnUnreachableReplicaFailsTheBatchAtIssue) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  rig.cluster.remote(rig.backend.peer).set_reachable(false);  // the application's hook; what an RC completion would do
  auto batch = reg.batch();
  batch.read(rig.peer_rank());

  // NOLINTNEXTLINE(clang-analyzer-deadcode.DeadStores): read after the catch, a path the analyser does not follow
  const auto start = std::chrono::steady_clock::now();
  try {
    (void) batch.await(1, std::chrono::milliseconds(500));
    FAIL() << "the batch waited for a replica marked unreachable";
  } catch (const commpass::EnvironmentError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::PEER_UNREACHABLE);
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds(50));
  EXPECT_EQ(rig.backend.captured_requests.size(), 0U) << "nothing is sent to a replica marked unreachable";
}

// An ERROR from a position the batch posted nothing to is dropped, as a stale
// reply is: a stranger cannot fail another node's batch.
TEST(RegisterBatch, AnErrorFromAnotherPositionIsIgnored) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  std::optional<bool> outcome;
  batch.await_async(1, [&](bool succeeded) { outcome = succeeded; }, std::chrono::milliseconds(2000));

  rig.backend.inject_error_from(rig.cluster.position("stranger"));
  (void) rig.loop.step(std::chrono::milliseconds(1));  // the injected ERROR is delivered here
  EXPECT_FALSE(outcome.has_value()) << "a stranger's ERROR failed the batch";

  rig.backend.reply = true;  // the real replica answers
  for (int i = 0; i < 100 && !outcome.has_value(); ++i) {
    (void) rig.loop.step(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(outcome, true);
}

// A reply whose header promises more body than its packet holds is garbage
// carrying a valid header, or a truncated frame. It is dropped without a throw
// and without touching the batch: neither a vote nor a stale count.
TEST(RegisterBatch, AReplyLongerThanItsPacketIsDroppedWithoutAThrow) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  auto reg = rig.reg();
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  std::optional<bool> outcome;
  batch.await_async(1, [&](bool succeeded) { outcome = succeeded; }, std::chrono::milliseconds(2000));

  rig.backend.reply = true;
  rig.backend.truncate_reply = true;
  const std::uint64_t stale_before = rig.engine->stale_replies();
  EXPECT_NO_THROW((void) rig.loop.step(std::chrono::milliseconds(1)));  // the truncated reply is delivered here
  EXPECT_FALSE(outcome.has_value()) << "a truncated reply completed the batch";
  EXPECT_FALSE(batch.ok(rig.peer_rank()));
  EXPECT_EQ(rig.engine->stale_replies(), stale_before) << "dropped as garbage, not counted as a stale reply";

  rig.backend.truncate_reply = false;  // the whole reply, through the same rig, still counts
  for (int i = 0; i < 100 && !outcome.has_value(); ++i) {
    (void) rig.loop.step(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(outcome, true);
}

// A handle or a batch over an id no register has throws `LogicError` (`register-use`), not a std::out_of_range
// out of the engine's map.
TEST(RegisterBatch, AnUnknownRegisterIdIsRefusedByCode) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  std::uint16_t unknown = 0;
  while (unknown == rig.reg_id || unknown == rig.reg_b) {
    ++unknown;
  }

  try {
    (void) registers::Register<std::uint16_t>(*rig.engine, unknown);
    FAIL() << "a handle over an id no register has must be refused by code";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_USE);
  }

  try {
    (void) rig.engine->begin_batch(unknown);
    FAIL() << "a batch over an id no register has must be refused by code";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_USE);
  }

  EXPECT_NO_THROW((void) rig.reg()) << "the real register's handle is unaffected";
}

// The message plane retransmits from the measured round trip, by Jacobson's
// estimator per peer. A sample is taken from a reply to a request that was not
// retransmitted (Karn's rule). The interval is clamped between the floor and
// the ceiling, and before any sample it is the ceiling.
TEST(RegisterBatch, BeforeASampleTheIntervalIsTheCeiling) {
  Rig rig;
  EXPECT_FALSE(rig.engine->round_trip(rig.peer_rank()).has_value());
  EXPECT_EQ(rig.engine->retransmit_interval(rig.reg_id), std::chrono::nanoseconds(registers::DEFAULT_RETRANSMIT));
}

TEST(RegisterBatch, TheRetransmitIntervalFollowsTheMeasuredRoundTrip) {
  using namespace std::chrono_literals;
  Rig rig;
  rig.backend.reply = true;
  rig.backend.reply_after = 500us;

  auto batch = rig.reg().batch();
  batch.read(rig.peer_rank());
  EXPECT_TRUE(batch.await(1, DEADLINE));

  const auto sample = rig.engine->round_trip(rig.peer_rank());
  ASSERT_TRUE(sample.has_value());
  EXPECT_GE(*sample, 500us);
  EXPECT_LT(*sample, 5ms);

  const auto interval = rig.engine->retransmit_interval(rig.reg_id);
  EXPECT_GE(interval, std::chrono::nanoseconds(registers::DEFAULT_RETRANSMIT_FLOOR)) << "the floor";
  EXPECT_LT(interval, std::chrono::nanoseconds(registers::DEFAULT_RETRANSMIT))
      << "below the ceiling once a sample exists";
}

TEST(RegisterBatch, ARetransmittedRankGivesNoRoundTripSample) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("slow", {.retransmit = 2ms});
  rig.backend.reply = true;
  rig.backend.reply_after = 5ms;  // past the first interval: the reply answers a retransmitted request

  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  EXPECT_TRUE(batch.await(1, 100ms));
  EXPECT_FALSE(rig.engine->round_trip(rig.peer_rank()).has_value())
      << "Karn's rule: no sample from a retransmitted request";
}

// The give-up: a rank silent for give_up_after ceilings is marked unreachable
// with the engine's own mark, and the batch that needs it throws
// `EnvironmentError` (`peer-unreachable`) at once.
TEST(RegisterBatch, AReplicaThatNeverAnswersIsGivenUpAfterTheBound) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("bounded", {.retransmit = 1ms, .give_up_after = 3});
  auto batch = reg.batch();
  batch.read(rig.peer_rank());

  const auto start = std::chrono::steady_clock::now();
  EXPECT_THROW((void) batch.await(1, 500ms), EnvironmentError);  // peer-unreachable: the batch needs the rank
  EXPECT_LT(std::chrono::steady_clock::now() - start, 200ms) << "well before the deadline";
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable());
  EXPECT_TRUE(rig.engine->marked_by_engine(rig.peer_rank()));
  EXPECT_EQ(rig.engine->give_ups(), 1U);
}

TEST(RegisterBatch, AGivenUpRankIsSparedWhenTheQuorumCanDoWithoutIt) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("spared", {.retransmit = 1ms, .give_up_after = 3});

  auto batch = reg.batch();
  batch.write(rig.self(), 7);
  batch.write(rig.peer_rank(), 7);
  EXPECT_TRUE(batch.await(1, 500ms))
      << "one success suffices: self's, at queue time; the batch ends before any retransmission";

  auto needing = reg.batch();
  needing.read(rig.peer_rank());
  EXPECT_THROW((void) needing.await(1, 500ms), EnvironmentError);  // the peer never answers: given up
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable());

  auto sparing = reg.batch();
  sparing.write(rig.self(), 8);
  sparing.write(rig.peer_rank(), 8);
  EXPECT_TRUE(sparing.await(1, 100ms)) << "a dead rank the quorum can spare is skipped";
  EXPECT_TRUE(sparing.ok(rig.self()));
  EXPECT_FALSE(sparing.ok(rig.peer_rank()));
}

// A given-up replica is probed every ceiling and taken back on its first
// PROBE_ACK; later batches include it again.
TEST(RegisterBatch, AGivenUpReplicaReturnsOnAProbe) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("probed", {.retransmit = 1ms, .give_up_after = 2});
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  EXPECT_THROW((void) batch.await(1, 200ms), EnvironmentError);
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable());

  rig.pump(15ms);  // the probe cron runs
  EXPECT_GE(rig.engine->probes_sent(), 1U);
  EXPECT_EQ(rig.backend.last_kind(), registers::MsgType::PROBE);

  rig.backend.answer_probe = true;
  rig.pump(15ms);
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable()) << "the first PROBE_ACK takes the replica back";
  EXPECT_FALSE(rig.engine->marked_by_engine(rig.peer_rank()));
  EXPECT_EQ(rig.engine->probes_answered(), 1U);

  rig.backend.reply = true;
  auto later = reg.batch();
  later.read(rig.peer_rank());
  EXPECT_TRUE(later.await(1, DEADLINE)) << "later batches include the returned rank";
}

// A mark the application made (a failure detector's say) is not the engine's:
// no probe goes out for it, and an answer would not clear it.
TEST(RegisterBatch, AMarkTheApplicationMadeIsNotProbed) {
  using namespace std::chrono_literals;
  Rig rig;
  rig.cluster.remote(rig.backend.peer).set_reachable(false);
  rig.pump(20ms);
  EXPECT_EQ(rig.engine->probes_sent(), 0U);
  EXPECT_FALSE(rig.engine->marked_by_engine(rig.peer_rank()));

  test_support::EngineAccess::answer_probe(*rig.engine, rig.backend.peer);
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable()) << "the engine clears only its own marks";
  EXPECT_EQ(rig.engine->probes_answered(), 0U);
}

// The one-sided retirement is the engine's per-rank bit, final within a run.
// A rank retired after a failed completion stays dead for one-sided batches
// whatever the flag says. The flag alone speaks for message-plane batches.
TEST(RegisterBatch, ARetiredRankStaysRetiredOnTheOneSidedPlane) {
  Rig rig;
  test_support::EngineAccess::retire(*rig.engine, rig.peer_rank());
  EXPECT_TRUE(rig.engine->retired(rig.peer_rank()));
  EXPECT_TRUE(rig.engine->is_dead(rig.peer_rank(), registers::Plane::ONE_SIDED));
  EXPECT_FALSE(rig.engine->is_dead(rig.peer_rank(), registers::Plane::MESSAGE))
      << "the flag is the message plane's; the bit is the one-sided plane's";

  rig.cluster.remote(rig.backend.peer).set_reachable(false);
  EXPECT_TRUE(rig.engine->is_dead(rig.peer_rank(), registers::Plane::MESSAGE));

  rig.cluster.remote(rig.backend.peer).set_reachable(true);
  test_support::EngineAccess::answer_probe(*rig.engine, rig.backend.peer);
  EXPECT_TRUE(rig.engine->retired(rig.peer_rank())) << "final within a run";
  EXPECT_TRUE(rig.engine->is_dead(rig.peer_rank(), registers::Plane::ONE_SIDED));
}

// One batch in flight per register. A second batch on a register with an open
// one throws `LogicError` (`register-use`) before any send, and the first
// batch is untouched. The register is free again once the first ended. A
// second register pipelines (TwoBatchesInFlightCompleteIndependently).
TEST(RegisterBatch, ASecondBatchOnOneRegisterIsRefusedByCode) {
  Rig rig;
  rig.backend.reply = true;
  auto first = rig.reg().batch();
  first.read(rig.peer_rank());
  // NOLINTNEXTLINE(clang-analyzer-deadcode.DeadStores): read after the catch, a path the analyser does not follow
  const std::size_t sends_before = rig.backend.sends;

  try {
    (void) rig.reg().batch();
    FAIL() << "a second batch on one register";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::REGISTER_USE);
  }
  EXPECT_EQ(rig.backend.sends, sends_before) << "refused before any send";

  EXPECT_TRUE(first.await(1, DEADLINE)) << "the first batch is untouched";
  auto third = rig.reg().batch();  // the first ended: the register is free again
  EXPECT_NO_THROW(third.read(rig.peer_rank()));
}

// A batch that was issued and is still in flight takes no more operations. Its message tells it from a closed batch,
// which completed or was abandoned.
TEST(RegisterBatch, AnIssuedBatchTakesNoMoreOperationsAndSaysSo) {
  Rig rig;  // the peer never replies: the batch stays in flight
  auto batch = rig.reg().batch();
  batch.read(rig.peer_rank());
  batch.await_async(1, [](bool /*succeeded*/) {}, std::chrono::milliseconds(2000));

  try {
    batch.read(rig.peer_rank());
    FAIL() << "an operation was queued into a batch in flight";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BATCH_STATE);
    EXPECT_NE(std::string(error.what()).find("register batch is issued"), std::string::npos) << error.what();
  }
}

// The measured interval can fall to the floor, and twenty retransmissions at
// the floor are four milliseconds. A bound counted in retransmissions would
// give up a live replica slower than that. The give-up is a bound in time:
// give_up_after ceilings of silence, whatever the measured interval
// retransmitted in between.
TEST(RegisterBatch, AReplicaSlowerThanTheIntervalIsNotGivenUpBeforeTheBound) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with(
      "patient", {.retransmit_floor = 100us, .retransmit = 5ms, .give_up_after = 4});  // the bound: 20 ms of silence
  rig.backend.reply = true;

  auto fast = reg.batch();  // a fast reply: the measured interval drops towards the floor
  fast.read(rig.peer_rank());
  EXPECT_TRUE(fast.await(1, DEADLINE));
  ASSERT_TRUE(rig.engine->round_trip(rig.peer_rank()).has_value());

  rig.backend.reply_after = 8ms;  // slower than many floor-paced retransmissions, well inside the 20 ms bound
  auto slow = reg.batch();
  slow.read(rig.peer_rank());
  EXPECT_TRUE(slow.await(1, 200ms)) << "a slow replica answers before the bound";
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable())
      << "not given up: the bound is in time, not in retransmissions";
  EXPECT_EQ(rig.engine->give_ups(), 0U);
}

// A stall of this node's loop looks like every replica's silence. The first
// tick after the stall runs before the poll that would deliver the replies
// waiting in the socket. The give-up takes two engine events past the bound,
// at least a ceiling apart: the poll between them delivers what arrived during
// the stall.
TEST(RegisterBatch, ALocalStallIsNotTheReplicasSilence) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("stalled", {.retransmit = 5ms, .give_up_after = 4});  // the bound: 20 ms
  rig.backend.reply = true;                                                     // the reply is ready at the first poll

  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  bool done = false;
  bool succeeded = false;
  batch.await_async(1, [&](bool result) {
    done = true;
    succeeded = result;
  });

  std::this_thread::sleep_for(30ms);  // the loop stalls past the bound with the reply queued
  rig.pump(60ms);
  EXPECT_TRUE(done);
  EXPECT_TRUE(succeeded) << "the reply waiting in the socket answers the batch";
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable()) << "our own stall is not the replica's silence";
  EXPECT_EQ(rig.engine->give_ups(), 0U);
}

// A batch's state lives in a slot of the engine's, not in a fresh map node
// with fresh vectors. A settled engine is one that has run a batch in every
// slot it uses. It allocates nothing per batch: no node, no vector, no set
// entry, no map entry. Every register operation is a batch, so an allocation
// per batch would be paid on each one.
TEST(RegisterBatch, ASettledEngineAllocatesNothingPerBatch) {
  if (!test_support::counting()) {
    GTEST_SKIP() << "the counting operator new is off under a sanitizer";
  }

  Rig rig;
  auto reg = rig.reg();

  // The warm-up. The slot's first batch grows its vectors and creates its two
  // timers. The loop's due heap keeps a stopped timer's node until its deadline
  // passes. Ten cycles leave the heap a capacity that the two nodes of the
  // eleventh fit in.
  for (std::uint16_t cycle = 1; cycle <= 10; ++cycle) {
    auto warm = reg.batch();
    warm.write(rig.self(), cycle);
    ASSERT_TRUE(warm.await(1, DEADLINE));
  }

  const std::uint64_t before = test_support::allocations();
  bool completed = false;
  {
    auto batch = reg.batch();
    batch.write(rig.self(), 11);
    completed = batch.await(1, DEADLINE);
  }
  const std::uint64_t after = test_support::allocations();
  EXPECT_TRUE(completed);
  EXPECT_EQ(after - before, 0U) << "a batch on a settled engine allocates nothing";
}

// A dead minority replica must be given up although every batch completes on
// the others before the bound. The silence belongs to the rank, across
// batches, and is read at each batch's issue. The batches themselves complete
// on self.
TEST(RegisterBatch, ADeadReplicaIsGivenUpAcrossBatchesThatCompleteWithoutIt) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("minority", {.retransmit = 1ms, .give_up_after = 3});  // the bound: 3 ms of silence

  for (int round = 0; round < 4; ++round) {
    auto batch = reg.batch();
    batch.write(rig.self(), static_cast<std::uint16_t>(round));
    batch.write(rig.peer_rank(), static_cast<std::uint16_t>(round));
    EXPECT_TRUE(batch.await(1, DEADLINE)) << "self's success completes the batch at once; the peer is never waited for";
    std::this_thread::sleep_for(2ms);
  }

  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable())
      << "silent since its first request, longer than the bound: given up at a later batch's issue";
  EXPECT_TRUE(rig.engine->marked_by_engine(rig.peer_rank()));
  EXPECT_EQ(rig.engine->give_ups(), 1U);
}

// A frame of any kind from a given-up replica is life: its first frame takes
// it back, not only a PROBE_ACK.
TEST(RegisterBatch, AFrameFromAGivenUpReplicaTakesItBack) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("returning", {.retransmit = 1ms, .give_up_after = 2});
  auto batch = reg.batch();
  batch.read(rig.peer_rank());
  EXPECT_THROW((void) batch.await(1, 200ms), EnvironmentError);
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable());

  rig.backend.inject_error_from(rig.backend.peer);  // a register frame from the peer (an ERROR nobody waits for)
  rig.pump(10ms);
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable()) << "the frame is life";
  EXPECT_FALSE(rig.engine->marked_by_engine(rig.peer_rank()));
}

// An unanswered batch retransmitted every measured interval floods a slow
// replica with duplicates of one request and slows it further. That storm
// makes a live replica look silent. Karn's backoff: each retransmission of a
// batch doubles its interval, up to the ceiling.
TEST(RegisterBatch, RetransmissionsBackOffToTheCeiling) {
  using namespace std::chrono_literals;
  Rig rig;
  const std::uint16_t id =
      rig.engine->create("backoff", VALUE_SIZE, {.retransmit_floor = 1ms, .retransmit = 8ms, .give_up_after = 1000});
  registers::Register<std::uint16_t> reg{*rig.engine, id};
  rig.backend.reply = true;

  {
    auto sample = reg.batch();  // a fast reply: the measured interval falls towards the 1 ms floor
    sample.read(rig.peer_rank());
    ASSERT_TRUE(sample.await(1, DEADLINE));
  }

  // The precondition: the one sample seeds the interval at three times the round trip (Jacobson's first sample). It
  // must leave room below the 8 ms ceiling for the doublings below. The bound is half the ceiling, not a quarter.
  // A round trip above 0.67 ms seeds above a quarter, and a sanitizer run on a loaded host can take that long. The
  // back-off under test is the same at either seed.
  ASSERT_LT(rig.engine->retransmit_interval(id), 4ms);

  rig.backend.reply = false;
  rig.backend.captured_times.clear();
  auto silent = reg.batch();
  silent.read(rig.peer_rank());
  EXPECT_FALSE(silent.await(1, 60ms)) << "the deadline, not an answer";

  const auto &times = rig.backend.captured_times;
  ASSERT_GE(times.size(), 4U) << "the first send and some retransmissions";
  // Without backoff a 1 ms interval sends ~60 times in 60 ms; with doubling
  // to the 8 ms ceiling (1, 2, 4, 8, 8, 8, ...) about ten.
  EXPECT_LE(times.size(), 12U) << "the retransmissions back off";

  const auto gap = [&](std::size_t i) {
    return std::chrono::duration_cast<std::chrono::microseconds>(times[i + 1] - times[i]);
  };
  EXPECT_LT(gap(0), 3ms) << "the first retransmission at the measured interval";
  EXPECT_GT(gap(times.size() - 2), 5ms) << "the last ones at the ceiling";
  for (std::size_t i = 0; i + 2 < times.size(); ++i) {
    // The slack is a quarter of the ceiling, wide enough for the scheduler's jitter on a busy host. The property is
    // the back-off, not the jitter.
    EXPECT_GE(gap(i + 1) + 2ms, gap(i)) << "gap " << i + 1 << " not shorter than gap " << i;
  }
}

// A replica may send a frame after our request (a request of its own, a
// probe, a stale reply) and then die. The batch waiting on it must still give
// it up. The frame reset its clock, and the retransmissions that
// follow are new requests to a silent replica. The clock starts at the first
// request sent since its last frame, whether that request is a first send or
// a retransmission.
TEST(RegisterBatch, AReplicaSilentSinceARetransmissionIsGivenUp) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("dies-after-a-frame", {.retransmit = 1ms, .give_up_after = 3});  // the bound: 3 ms
  auto batch = reg.batch();
  batch.read(rig.peer_rank());

  // The peer's own frame, an answer to nobody's probe, arrives at the first poll, after our request. That is life;
  // then the peer dies.
  rig.backend.bare_frame_kind = registers::MsgType::PROBE_ACK;

  EXPECT_THROW((void) batch.await(1, 500ms), EnvironmentError)
      << "given up well before the deadline: silent since the retransmission after its frame";
  EXPECT_FALSE(rig.cluster.remote(rig.backend.peer).reachable());
  EXPECT_TRUE(rig.engine->marked_by_engine(rig.peer_rank()));
  EXPECT_EQ(rig.engine->give_ups(), 1U);
}

// A completed batch's handle, kept for its results, ends after the register's
// next batch opened. Ending it must not free the register under that next
// batch.
TEST(RegisterBatch, EndingACompletedHandleKeepsTheNextBatchsRegisterClaimed) {
  Rig rig;
  rig.backend.reply = true;
  auto reg = rig.reg();

  std::optional<decltype(reg.batch())> first;
  first.emplace(reg.batch());
  first->read(rig.peer_rank());
  ASSERT_TRUE(first->await(1, DEADLINE));  // completed: the register is free, the handle kept for its results

  auto second = reg.batch();
  second.read(rig.peer_rank());
  first.reset();  // the completed handle ends while the second batch is open
  EXPECT_THROW((void) reg.batch(), LogicError) << "the second batch still holds the register";
  EXPECT_TRUE(second.await(1, DEADLINE)) << "the second batch is untouched";
}

// Two engine events on one register without a poll between them are one
// strike, not two. Here they are two self-completing batches issued back to
// back after a stall of this loop. The second strike counts only at an event
// at least a ceiling after the first, so that the poll in between has
// delivered the frames waiting in the socket.
TEST(RegisterBatch, TwoIssuesWithoutAPollBetweenAreOneStrike) {
  using namespace std::chrono_literals;
  Rig rig;
  auto reg = rig.reg_with("twice", {.retransmit = 5ms, .give_up_after = 4});  // the bound: 20 ms
  rig.backend.reply = true;  // the peer's reply is ready at the next poll

  {
    auto asked = reg.batch();
    asked.write(rig.self(), 1);
    asked.write(rig.peer_rank(), 1);
    // Self's success completes it at once. The peer's request is out and its reply waits for a poll.
    ASSERT_TRUE(asked.await(1, DEADLINE));
  }

  std::this_thread::sleep_for(30ms);  // the loop stalls past the bound with the reply queued
  auto one = reg.batch();
  one.write(rig.self(), 2);
  ASSERT_TRUE(one.await(1, DEADLINE));  // the first event: a strike
  auto two = reg.batch();
  two.write(rig.self(), 3);
  ASSERT_TRUE(two.await(1, DEADLINE));  // the second event, no poll between
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable()) << "one strike: the poll between never ran";
  EXPECT_EQ(rig.engine->give_ups(), 0U);

  rig.pump(10ms);  // the poll delivers the reply: the clock resets
  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable());
  EXPECT_EQ(rig.engine->give_ups(), 0U);
}

// The bound belongs to a register, and so does the clock. A register gives up
// only a replica it asked and that stayed silent for its own bound. A hasty
// register beside a patient one does not give up the patient one's slow
// replica.
TEST(RegisterBatch, AnotherRegistersBoundDoesNotGiveUpAReplicaItNeverAsked) {
  using namespace std::chrono_literals;
  Rig rig;
  auto patient = rig.reg_with("patient", {.retransmit = 5ms, .give_up_after = 200});  // the bound: 1 s
  auto hasty = rig.reg_with("hasty", {.retransmit = 1ms, .give_up_after = 2});        // the bound: 2 ms
  rig.backend.reply = true;
  rig.backend.reply_after = 30ms;  // the peer answers 30 ms after a request first reached it

  auto slow = patient.batch();
  slow.read(rig.peer_rank());
  bool done = false;
  bool succeeded = false;
  slow.await_async(1, [&](bool result) {
    done = true;
    succeeded = result;
  });

  const auto until = std::chrono::steady_clock::now() + 20ms;
  // The hasty register issues self-only batches. Each issue reads the silence against the hasty register's bound.
  while (std::chrono::steady_clock::now() < until) {
    auto hasty_batch = hasty.batch();
    hasty_batch.write(rig.self(), 1);
    ASSERT_TRUE(hasty_batch.await(1, DEADLINE));
    rig.pump(1ms);
  }

  EXPECT_TRUE(rig.cluster.remote(rig.backend.peer).reachable()) << "the hasty register never asked the peer";
  EXPECT_EQ(rig.engine->give_ups(), 0U);

  rig.pump(40ms);  // the patient register's reply arrives
  EXPECT_TRUE(done);
  EXPECT_TRUE(succeeded) << "the patient batch completes on the slow reply";
}

// The reply finds its batch by the op id, which carries the batch's slot,
// instead of scanning the sixty-four slots per reply. The lookup must keep
// two readings. A reply naming an ended batch's op id is stale, counted and
// harmless. A reply naming the op id of a batch whose slot a later batch
// reuses is stale too, and the later batch completes on its own reply.
TEST(RegisterBatch, AReplyNamingAnEndedBatchsOpIdIsCountedStale) {
  Rig rig;
  const std::uint64_t stale_before = rig.engine->stale_replies();
  {
    auto batch = rig.reg().batch();
    batch.read(rig.peer_rank());
    EXPECT_FALSE(batch.await(1, std::chrono::milliseconds(20))) << "no reply: the deadline ends the batch";
  }  // the handle ends the batch

  rig.backend.reply = true;  // the backend now answers the request it captured, with the ended batch's op id
  (void) rig.loop.step(std::chrono::milliseconds(1));
  EXPECT_EQ(rig.engine->stale_replies(), stale_before + 1);
}

TEST(RegisterBatch, AReplyNamingAReusedSlotsOldOpIdIsStaleAndTheLiveBatchCompletesOnItsOwn) {
  Rig rig;
  {
    auto old = rig.reg().batch();
    old.read(rig.peer_rank());
    EXPECT_FALSE(old.await(1, std::chrono::milliseconds(20)));
  }  // its slot is free again: the next batch takes it

  const std::uint64_t stale_before = rig.engine->stale_replies();
  auto live = rig.reg().batch();
  live.read(rig.peer_rank());

  // The old request's reply first (the backend answers the captured requests from the back once the newest is set
  // aside).
  const std::vector<std::uint8_t> newest = rig.backend.captured_requests.back();
  rig.backend.captured_requests.pop_back();
  rig.backend.answer_last_first = true;
  rig.backend.reply = true;
  (void) rig.loop.step(std::chrono::milliseconds(1));
  EXPECT_EQ(rig.engine->stale_replies(), stale_before + 1)
      << "the old op id names no live batch, whatever slot it sits in";

  // Then the live batch's own reply.
  rig.backend.captured_requests.push_back(newest);
  EXPECT_TRUE(live.await(1, std::chrono::milliseconds(200)));
  EXPECT_TRUE(live.ok(rig.peer_rank()));
}

// A batch keeps a pointer to its register instead of looking it up by id at
// every step. A register created while a batch is open may rehash the table.
// It must leave the batch's register where it was, and the batch completes
// with its value.
TEST(RegisterBatch, ARegisterCreatedWhileABatchIsOpenLeavesTheBatchsRegisterInPlace) {
  Rig rig;
  rig.backend.reply = true;
  auto batch = rig.reg().batch();
  batch.read(rig.peer_rank());

  for (int i = 0; i < 40; ++i) {
    (void) rig.engine->create("later-" + std::to_string(i), VALUE_SIZE, {});
  }

  EXPECT_TRUE(batch.await(1, DEADLINE));
  EXPECT_TRUE(batch.ok(rig.peer_rank()));
  EXPECT_EQ(batch.value(rig.peer_rank()), 0xcdabU);
}

// An id nothing was created under throws `LogicError` (`register-use`), through the bisection of the sorted index.
TEST(RegisterBatch, AnIdOutsideTheTableIsRefusedByCode) {
  Rig rig;
  try {
    const registers::Register<std::uint16_t> stranger{
        *rig.engine, static_cast<std::uint16_t>(rig.reg_id ^ 0x5A5AU)};  // the handle checks its id
    FAIL() << "an id nothing was created under names no register";
  } catch (const commpass::LogicError &error) {
    EXPECT_EQ(error.code(), commpass::ErrorCode::REGISTER_USE);
  }
}
