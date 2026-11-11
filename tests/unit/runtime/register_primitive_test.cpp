#include "backends/backend.h"
#include "privilege.h"
#include "probe_backend.h"
#include "runtime/actions/routine_table.h"
#include "runtime/loop.h"
#include "runtime/registers/engine.h"
#include "runtime/registers/message.h"
#include "system/cluster.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unistd.h>

using namespace commpass;
using namespace register_test;

namespace {
struct Rig {  // one replica engine + two fabricated peers, no wire
  system::Cluster cluster{std::string("lo")};
  ProbeBackend backend;
  runtime::Loop loop{&backend};
  std::optional<registers::Engine> engine;
  std::uint16_t reg{};

  /** A second register, for the tests that cross registers. The reply-cache
   *  entry is per (client, register), so what happens on one register must
   *  not be visible to a retransmission on the other. */
  std::uint16_t reg_b{};

  Rig() {
    test_support::assign_positions(cluster,
                                   {{.name = "peer-0", .ip = "10.1.2.3"}, {.name = "peer-1", .ip = "10.1.2.4"}});
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.3"), "peer-0"));
    // A second client, so a test can probe the replica without disturbing
    // peer 0's reply-cache entries. Its rank is whatever the engine's
    // (IP, port) sort makes it: tests address peers by identity, never by rank.
    cluster.add_remote(make_remote(net::IpAddress("10.1.2.4"), "peer-1"));

    engine.emplace(&backend, cluster, loop);
    reg = engine->create("slot", 2, {});
    reg_b = engine->create("slot-b", 2, {});
  }

  /** The n-th fabricated peer, in the order they were added. */
  [[nodiscard]] const system::RemoteSystem &peer(std::size_t n) const { return cluster.remotes()[n]; }

  /** Deliver a request about `reg_id` as `sender`. */
  void deliver_on(std::uint16_t reg_id, const system::RemoteSystem &sender, registers::MsgType type,
                  std::uint64_t op_id, std::uint64_t detail, std::span<const std::uint8_t> value) {
    Wire wire(type, reg_id, op_id, detail, value);
    auto packet = wire.packet();
    net::Frame<> frame(sender.position(), packet);
    loop.routines().execute(frame);
  }

  void deliver_from(const system::RemoteSystem &sender, registers::MsgType type, std::uint64_t op_id,
                    std::uint64_t detail, std::span<const std::uint8_t> value) {
    deliver_on(reg, sender, type, op_id, detail, value);
  }

  /** Deliver as peer 0, the client every test speaks as by default. */
  void deliver(registers::MsgType type, std::uint64_t op_id, std::uint64_t detail,
               std::span<const std::uint8_t> value) {
    deliver_from(peer(0), type, op_id, detail, value);
  }
};

constexpr std::array<std::uint8_t, 2> FIRST_VALUE{0x11, 0x12};
constexpr std::array<std::uint8_t, 2> SECOND_VALUE{0x21, 0x22};
constexpr std::array<std::uint8_t, 2> THIRD_VALUE{0x31, 0x32};
}  // namespace

TEST(RegisterPrimitive, ReadWriteCasServeAndReply) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;

  // READ of a fresh slot: zeroed bytes.
  rig.deliver(registers::MsgType::READ, 1, 0, {});
  ASSERT_EQ(rig.backend.sends, 1U);
  auto reply = header_of(rig.backend.last_sent);
  EXPECT_EQ(reply.type, registers::MsgType::READ_REPLY);
  EXPECT_EQ(reply.op_id, 1U);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], 0U);

  // WRITE, then READ it back.
  rig.deliver(registers::MsgType::WRITE, 2, 0, FIRST_VALUE);
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::WRITE_ACK);
  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], FIRST_VALUE[0]);

  // CAS with the right expected: swaps, detail==1, reports the prior bytes.
  std::array<std::uint8_t, 4> cas1{FIRST_VALUE[0], FIRST_VALUE[1], SECOND_VALUE[0], SECOND_VALUE[1]};
  rig.deliver(registers::MsgType::CAS, 4, 0, cas1);
  reply = header_of(rig.backend.last_sent);
  EXPECT_EQ(reply.type, registers::MsgType::CAS_REPLY);
  EXPECT_EQ(reply.detail, 1U);  // swapped
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], FIRST_VALUE[0]);

  // CAS with a stale expected: no swap, detail==0, reports what is there (SECOND_VALUE).
  std::array<std::uint8_t, 4> cas2{FIRST_VALUE[0], FIRST_VALUE[1], 0x33, 0x34};
  rig.deliver(registers::MsgType::CAS, 5, 0, cas2);
  reply = header_of(rig.backend.last_sent);
  EXPECT_EQ(reply.detail, 0U);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);

  // A failed compare must not have installed `desired` either. The reply alone
  // cannot show this: it reports the prior bytes, which are the same SECOND_VALUE
  // whether or not the swap wrongly happened. So read the slot back.
  rig.deliver(registers::MsgType::READ, 6, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);      // not 0x33
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader) + 1], SECOND_VALUE[1]);  // not 0x34
}

TEST(RegisterPrimitive, RetransmittedCasReplaysWithoutReexecuting) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  rig.deliver(registers::MsgType::WRITE, 1, 0, FIRST_VALUE);
  std::array<std::uint8_t, 4> cas{FIRST_VALUE[0], FIRST_VALUE[1], SECOND_VALUE[0], SECOND_VALUE[1]};
  rig.deliver(registers::MsgType::CAS, 2, 0, cas);  // executes: slot = SECOND_VALUE, detail 1
  const auto first = rig.backend.last_sent;

  rig.deliver(registers::MsgType::CAS, 2, 0, cas);  // a retransmission of the same op
  // A byte-identical replay. Had it re-executed, expected FIRST_VALUE against slot SECOND_VALUE
  // would now report detail 0 and prior SECOND_VALUE.
  EXPECT_EQ(rig.backend.last_sent, first);

  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);  // still SECOND_VALUE
}

TEST(RegisterPrimitive, RetransmittedWriteCannotResurrectOverwrittenValue) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  rig.deliver(registers::MsgType::WRITE, 1, 0, FIRST_VALUE);
  rig.deliver(registers::MsgType::WRITE, 2, 0, SECOND_VALUE);  // a later write wins
  rig.deliver(registers::MsgType::WRITE, 1, 0, FIRST_VALUE);   // stale duplicate: op 1 < cached 2
  EXPECT_EQ(rig.backend.sends, 2U);                            // dropped: not even an ack

  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);
}

// The execute-before-reply pin. The reply's packet allocation throws, and the
// execution plus the cache entry must already be durable. The client's
// retransmission then replays the correct answer instead of re-executing.
TEST(RegisterPrimitive, ExecutesAndCachesBeforeReplying) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  ASSERT_EQ(rig.engine->replicas(), 3U);  // two distinct clients + this replica
  rig.deliver(registers::MsgType::WRITE, 1, 0, FIRST_VALUE);
  std::array<std::uint8_t, 4> cas{FIRST_VALUE[0], FIRST_VALUE[1], SECOND_VALUE[0], SECOND_VALUE[1]};

  rig.backend.fail_next_create = true;
  Wire wire(registers::MsgType::CAS, rig.reg, 2, 0, cas);
  auto packet = wire.packet();
  net::Frame<> frame(rig.peer(0).position(), packet);
  EXPECT_THROW(rig.loop.routines().execute(frame), std::runtime_error);

  // The swap must already have landed. Consider a replica that computes the
  // answer, sends, and only then swaps and caches. Without this probe it would
  // pass every assertion below. The throw would leave the slot at FIRST_VALUE and the
  // cache empty. The retransmission would re-execute against that unchanged FIRST_VALUE
  // and produce a byte-identical CAS_REPLY.
  //
  // The probe must come from the other peer. A second request from peer 0
  // would overwrite its single cache entry with a newer op_id and turn the
  // retransmission below into a stale-duplicate DROP.
  rig.deliver_from(rig.peer(1), registers::MsgType::READ, 1, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);  // swapped before replying

  const auto sends_before = rig.backend.sends;
  rig.deliver(registers::MsgType::CAS, 2, 0, cas);  // the retransmission
  ASSERT_EQ(rig.backend.sends, sends_before + 1);
  const auto reply = header_of(rig.backend.last_sent);
  EXPECT_EQ(reply.type, registers::MsgType::CAS_REPLY);
  EXPECT_EQ(reply.detail, 1U);  // the original execution's outcome, replayed
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], FIRST_VALUE[0]);

  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);  // executed once
}

// The exactly-once entry is per (client, register). It rests on a discipline
// the engine enforces: one batch in flight per register, op ids from one
// counter. So a client has at most one unanswered op per register, the only
// op a replay can ever be asked for there. A read leaves the entry alone
// (reads are not cached). A cas claims it, after which the older op is a
// stale duplicate.
TEST(RegisterPrimitive, OneDedupEntryPerClientAndRegister) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;

  // op 1: cas on A against the zeroed slot -> swapped, slot A = SECOND_VALUE.
  const std::array<std::uint8_t, 4> cas_a{0, 0, SECOND_VALUE[0], SECOND_VALUE[1]};
  rig.deliver(registers::MsgType::CAS, 1, 0, cas_a);
  const auto first = rig.backend.last_sent;
  ASSERT_EQ(header_of(first).detail, 1U);

  // Retransmission of op 1: byte-identical REPLAY. A re-execution would
  // compare the zero `expected` against SECOND_VALUE and answer detail 0 and prior SECOND_VALUE.
  rig.deliver(registers::MsgType::CAS, 1, 0, cas_a);
  EXPECT_EQ(rig.backend.last_sent, first);

  // Slot A changed exactly once (probed from the other peer, whose entries
  // are its own): a second swap of SECOND_VALUE -> SECOND_VALUE is invisible in the reply alone.
  rig.deliver_from(rig.peer(1), registers::MsgType::READ, 1, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);

  // op 2: a READ on B. Served, but it touches no entry (reads are not cached)...
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::READ, 2, 0, {});
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::READ_REPLY);
  EXPECT_EQ(header_of(rig.backend.last_sent).reg_id, rig.reg_b);
  // ...so a late retransmission of op 1 (on A) still replays.
  rig.deliver(registers::MsgType::CAS, 1, 0, cas_a);
  EXPECT_EQ(rig.backend.last_sent, first);

  // op 3: a CAS on B. With several batches in flight the client may have ops
  // on A and B unanswered at once, so B's entry is its own: A's reply stays
  // cached.
  const std::array<std::uint8_t, 4> cas_b{0, 0, FIRST_VALUE[0], FIRST_VALUE[1]};
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::CAS, 3, 0, cas_b);
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::CAS_REPLY);
  EXPECT_EQ(header_of(rig.backend.last_sent).reg_id, rig.reg_b);
  EXPECT_EQ(rig.engine->reply_cache_entries(), 2U) << "one entry per (client, register) with a cached reply";

  // A late retransmission of op 1 on A still replays: a per-client entry
  // would have been overwritten by op 3 and dropped it.
  rig.deliver(registers::MsgType::CAS, 1, 0, cas_a);
  EXPECT_EQ(rig.backend.last_sent, first);

  // And no replay re-executed anything: A is still SECOND_VALUE.
  rig.deliver_from(rig.peer(1), registers::MsgType::READ, 2, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);
}

// The same op id on another register is that register's own op: the entry is
// per (client, register). It executes there and claims B's entry. A's entry is
// untouched, so a retransmission on A still replays A's answer. A single entry
// per client would execute it instead. With several batches in flight that
// would re-execute a CAS whose reply was merely late. Below the cached op id,
// a request is the ordinary stale duplicate.
TEST(RegisterPrimitive, SameOpIdOnAnotherRegisterIsItsOwnOp) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;

  // op 7 on A: swapped, slot A = SECOND_VALUE, entry (peer 0, A) = op 7.
  const std::array<std::uint8_t, 4> cas_a{0, 0, SECOND_VALUE[0], SECOND_VALUE[1]};
  rig.deliver(registers::MsgType::CAS, 7, 0, cas_a);
  const auto on_a = rig.backend.last_sent;
  ASSERT_EQ(header_of(on_a).detail, 1U);

  // The same op id on B. Executed (not replayed): the answer names B and the
  // swap really happens, so B's slot holds FIRST_VALUE afterwards.
  const std::array<std::uint8_t, 4> cas_b{0, 0, FIRST_VALUE[0], FIRST_VALUE[1]};
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::CAS, 7, 0, cas_b);
  const auto on_b = rig.backend.last_sent;
  EXPECT_NE(on_b, on_a);
  EXPECT_EQ(header_of(on_b).type, registers::MsgType::CAS_REPLY);
  EXPECT_EQ(header_of(on_b).reg_id, rig.reg_b);
  EXPECT_EQ(header_of(on_b).detail, 1U) << "the CAS must have executed, not been replayed from A's entry";
  rig.deliver_on(rig.reg_b, rig.peer(1), registers::MsgType::READ, 1, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], FIRST_VALUE[0]);

  // B's entry is op 7, so a retransmission on B replays from it.
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::CAS, 7, 0, cas_b);
  EXPECT_EQ(rig.backend.last_sent, on_b);

  // A's entry is still op 7 too: op 7 on A again is a retransmission there,
  // replayed byte for byte. A re-execution would compare the zeroed
  // `expected` against the installed SECOND_VALUE and answer detail 0.
  rig.deliver(registers::MsgType::CAS, 7, 0, cas_a);
  EXPECT_EQ(rig.backend.last_sent, on_a) << "A's reply must survive the op on B";
  EXPECT_EQ(rig.engine->reply_cache_entries(), 2U);

  // An op id below the cached one is the ordinary stale duplicate: dropped
  // outright, on either register, with no reply at all.
  const auto sends = rig.backend.sends;
  rig.deliver(registers::MsgType::CAS, 6, 0, cas_a);
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::CAS, 6, 0, cas_b);
  EXPECT_EQ(rig.backend.sends, sends);
  rig.deliver_from(rig.peer(1), registers::MsgType::READ, 2, 0, {});
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0])
      << "slot A must still hold its single install";
}

// The dedup state is one entry per (client, register) that was written or
// CASed. Creating registers allocates nothing, serving a read allocates
// nothing, and a second client's write on the same register is its own entry.
TEST(RegisterPrimitive, ReplyCacheHasOneEntryPerClientAndRegister) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;  // two registers already
  EXPECT_EQ(rig.engine->reply_cache_entries(), 0U);
  for (int k = 0; k < 16; ++k) {
    (void) rig.engine->create("reg-" + std::to_string(k), 64, {});
  }
  EXPECT_EQ(rig.engine->reply_cache_entries(), 0U) << "a register allocates no dedup state";

  rig.deliver(registers::MsgType::READ, 1, 0, {});
  EXPECT_EQ(rig.engine->reply_cache_entries(), 0U) << "a read is not cached";

  rig.deliver(registers::MsgType::WRITE, 2, 0, FIRST_VALUE);
  EXPECT_EQ(rig.engine->reply_cache_entries(), 1U);
  rig.deliver_on(rig.reg_b, rig.peer(0), registers::MsgType::WRITE, 3, 0, SECOND_VALUE);
  EXPECT_EQ(rig.engine->reply_cache_entries(), 2U) << "the same client on another register";
  rig.deliver_from(rig.peer(1), registers::MsgType::WRITE, 1, 0, THIRD_VALUE);
  EXPECT_EQ(rig.engine->reply_cache_entries(), 3U) << "another client on the first register";
  rig.deliver(registers::MsgType::WRITE, 4, 0, THIRD_VALUE);
  EXPECT_EQ(rig.engine->reply_cache_entries(), 3U) << "a later op of a known pair reuses its entry";
}

// Reads bypass the cache. A re-executed read returns a fresher, still legal
// snapshot. Caching one would only copy the slot on the hottest path and
// retire the client's previous cas or write reply for nothing. After a read
// (op n+1, not stored) the entry still holds op n: a late retransmission of
// op n replays, a retransmission of the read re-executes (idempotent).
TEST(RegisterPrimitive, ReadsBypassTheReplyCache) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Rig rig;
  rig.deliver(registers::MsgType::WRITE, 1, 0, FIRST_VALUE);
  const std::array<std::uint8_t, 4> cas{FIRST_VALUE[0], FIRST_VALUE[1], SECOND_VALUE[0], SECOND_VALUE[1]};
  rig.deliver(registers::MsgType::CAS, 2, 0, cas);  // slot = SECOND_VALUE; entry = op 2's CAS_REPLY
  const auto cached = rig.backend.last_sent;
  ASSERT_EQ(header_of(cached).detail, 1U);

  // A served READ (op 3) leaves the entry as it was: op 2 still replays,
  // byte for byte, afterwards. Cached, op 3 would have made op 2 a DROP.
  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::READ_REPLY);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], SECOND_VALUE[0]);
  rig.deliver(registers::MsgType::CAS, 2, 0, cas);
  EXPECT_EQ(rig.backend.last_sent, cached);

  // The other peer moves the slot on. The re-executed read (op 3 again) sees
  // the new value, since it was never cached, and still leaves op 2 replayable.
  rig.deliver_from(rig.peer(1), registers::MsgType::WRITE, 1, 0, THIRD_VALUE);
  rig.deliver(registers::MsgType::READ, 3, 0, {});
  EXPECT_EQ(header_of(rig.backend.last_sent).type, registers::MsgType::READ_REPLY);
  EXPECT_EQ(rig.backend.last_sent[sizeof(registers::RegisterHeader)], THIRD_VALUE[0]);
  rig.deliver(registers::MsgType::CAS, 2, 0, cas);
  EXPECT_EQ(rig.backend.last_sent, cached);
}
