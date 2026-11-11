// Drives abd_classic::ReplicaState and abd_classic::Operation through hand-built and randomized message schedules,
// with no network and no Commpass instance. The targeted schedules (a) to (f) pin one ABD invariant each:
// - the write-back that prevents new-old inversion;
// - the wid tiebreak under concurrent writers;
// - duplicate-reply accounting;
// - the fresh-register fast path;
// - the separation of the query replies from the propagate acks;
// - the proposal floor, which keeps the tag of an aborted write from being reused.
// The randomized runs are validated with a register-specific linearizability check, sound for unique writes, which
// tags guarantee. They model aborted writes too: a deadline fires mid-propagate and the same handle writes again.
// The floor is the `m_last_seq` of the Operation, as in abd_core.h.
//
// Below the protocol: the rank order, the split of the peer list into the replica set, and the latency dump.
#include "abd_classic_core.h"
#include "commpass.h"
#include "latency_dump.h"
#include "net/header/frame_header.h"
#include "peers.h"
#include "privilege.h"
#include "probe_backend.h"
#include "system/cluster.h"
#include "system/role.h"
#include "two_process.h"
#include "utils/constants.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;

using namespace abd_classic;
using commpass::registers::Tag;

namespace {

constexpr std::size_t REPLICAS = 5;
constexpr std::size_t QUORUM = (REPLICAS / 2) + 1;

struct Sim {
  std::vector<ReplicaState> replicas;

  explicit Sim(std::size_t value_size) {
    for (std::size_t index = 0; index < REPLICAS; ++index) {
      replicas.emplace_back(value_size);
    }
  }

  // The query delivered to `ranks`: each replica answers with its current pair.
  void query(Operation &operation, std::initializer_list<std::size_t> ranks) {
    for (const auto rank : ranks) {
      operation.on_query_reply(rank, replicas[rank].tag(), replicas[rank].value());
    }
  }

  // The propagate delivered to `ranks`: install, then ack, and the order matters. The ack is unconditional, exactly
  // like the real replica: install decides strictly-greater on its own, and the ack goes out either way.
  void propagate(Operation &operation, std::initializer_list<std::size_t> ranks) {
    for (const auto rank : ranks) {
      replicas[rank].install(operation.prop_tag(), operation.prop_value());
      operation.on_propagate_ack(rank);
    }
  }
};

std::vector<std::uint8_t> value_of(std::uint8_t byte) {
  return {byte};
}

}  // namespace

// The wire layout is pinned by static_asserts in the header. This pins the size of the header, 24 bytes, and that
// the first magic byte differs from the first byte of a library frame, `net::FrameHeader::MAGIC`.
TEST(AbdClassicWire, MagicPairIsNotTheLibrarys) {
  EXPECT_NE(WireHeader::MAGIC0, commpass::net::FrameHeader::MAGIC);
  EXPECT_EQ(sizeof(WireHeader), 24U);
}

// (a) The new-old-inversion schedule: a write reaches one replica of the read quorum, the writer crashes, a later
// read uses a disjoint majority. The reader's mandatory write-back is what keeps the second read new.
TEST(AbdClassicProtocol, WriteBackPreventsNewOldInversion) {
  Sim sim(1);
  // Writer (wid 1) queries {0,1,2}, picks tag (1,1)...
  Operation writer;
  writer.start(Operation::Kind::WRITE, 0, 1, 1, value_of(11));
  sim.query(writer, {0, 1, 2});
  ASSERT_EQ(writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);
  ASSERT_EQ(writer.prop_tag(), Tag::make(1, 1));
  // ...but its propagate reaches only replica 2, then the writer crashes.
  sim.propagate(writer, {2});
  ASSERT_NE(writer.phase(), Operation::Phase::DONE);

  // Reader A queries {2,3,4}: max is (1,1) seen once -> fast read forbidden.
  Operation reader_a;
  reader_a.start(Operation::Kind::READ, 0, 2, 1, {});
  sim.query(reader_a, {2, 3, 4});
  ASSERT_EQ(reader_a.advance(QUORUM, 3), Operation::Phase::PROPAGATE);  // write-back required
  sim.propagate(reader_a, {2, 3, 4});
  ASSERT_EQ(reader_a.advance(QUORUM, 3), Operation::Phase::DONE);
  EXPECT_EQ(reader_a.result()[0], 11);

  // Reader B (after A) queries the disjoint majority {0,1,3}: replica 3 carries (1,1) thanks to the write-back of A,
  // so there is no inversion.
  Operation reader_b;
  reader_b.start(Operation::Kind::READ, 0, 3, 1, {});
  sim.query(reader_b, {0, 1, 3});
  (void) reader_b.advance(QUORUM, 4);
  EXPECT_EQ(reader_b.max_tag(), Tag::make(1, 1));
  EXPECT_EQ(reader_b.result()[0], 11);
}

// (b) Two concurrent writers observing the same max seq: the wid tiebreak must make every replica converge to the
// same winner, whatever the delivery order.
TEST(AbdClassicProtocol, ConcurrentWritersConvergeViaWidTiebreak) {
  Sim sim(1);
  Operation first_writer;
  first_writer.start(Operation::Kind::WRITE, 0, 1, 1, value_of(101));
  Operation second_writer;
  second_writer.start(Operation::Kind::WRITE, 0, 1, 1, value_of(102));
  sim.query(first_writer, {0, 1, 2});
  sim.query(second_writer, {2, 3, 4});
  ASSERT_EQ(first_writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);
  ASSERT_EQ(second_writer.advance(QUORUM, 2), Operation::Phase::PROPAGATE);
  ASSERT_EQ(first_writer.prop_tag(), Tag::make(1, 1));
  ASSERT_EQ(second_writer.prop_tag(), Tag::make(1, 2));  // same seq, higher wid

  // Deliver in opposite orders on different replicas.
  sim.propagate(first_writer, {0, 1, 2});
  sim.propagate(second_writer, {0, 1, 2, 3, 4});
  sim.propagate(first_writer, {3, 4});  // the first writer arrives late at 3 and 4: it must not regress them

  for (const auto &replica : sim.replicas) {
    EXPECT_EQ(replica.tag(), Tag::make(1, 2));
    EXPECT_EQ(replica.value()[0], 102);
  }
}

// (c) A retransmitted query reply from a rank that has since moved on must not be counted twice. This is the gate
// that keeps the fast read honest. If a duplicate bumped m_max_count, two agreeing replicas could pass for a quorum
// and license a one-round read of a tag that is not quorum-durable.
TEST(AbdClassicProtocol, DuplicateReplyWithHigherTagNeitherVotesNorRaisesMax) {
  Operation operation;
  operation.start(Operation::Kind::READ, 0, 1, 1, {});
  operation.on_query_reply(0, Tag::make(3, 1), value_of(5));
  operation.on_query_reply(1, Tag::make(3, 1), value_of(5));
  ASSERT_EQ(operation.votes().count(), 2U);

  // Replica 0 answers again, now carrying a strictly higher pair.
  operation.on_query_reply(0, Tag::make(9, 2), value_of(7));
  EXPECT_EQ(operation.votes().count(), 2U);         // no third vote
  EXPECT_EQ(operation.max_tag(), Tag::make(3, 1));  // and the max did not move

  // Two agreeing replicas are still short of the quorum: no fast read.
  EXPECT_EQ(operation.advance(QUORUM, 1), Operation::Phase::QUERY);
  operation.on_query_reply(2, Tag::make(3, 1), value_of(5));
  EXPECT_EQ(operation.advance(QUORUM, 1), Operation::Phase::DONE);
  EXPECT_EQ(operation.result()[0], 5);
}

// (d) A read of an untouched register: the whole quorum unanimously reports Tag{}. That is the degenerate case of
// the fast path: one round trip, the zero value.
TEST(AbdClassicProtocol, FreshRegisterReadIsUnanimousAndFast) {
  Sim sim(1);
  Operation reader;
  reader.start(Operation::Kind::READ, 0, 1, 1, {});
  sim.query(reader, {1, 3, 4});
  ASSERT_EQ(reader.advance(QUORUM, 1), Operation::Phase::DONE);  // no write-back needed
  EXPECT_EQ(reader.max_tag(), Tag{});
  EXPECT_EQ(reader.result()[0], 0);

  // Nothing was propagated, so every replica is still pristine.
  for (const auto &replica : sim.replicas) {
    EXPECT_EQ(replica.tag(), Tag{});
  }
}

// (e) The query and the propagate share one QuorumTracker, reset at the transition. A query reply that lands during
// PROPAGATE must be dropped: counting it would let a stale query reply stand in for a durability ack.
TEST(AbdClassicProtocol, LateQueryReplyDuringPropagateIsDropped) {
  Operation writer;
  writer.start(Operation::Kind::WRITE, 0, 1, 1, value_of(42));
  writer.on_query_reply(0, Tag{}, value_of(0));
  writer.on_query_reply(1, Tag{}, value_of(0));
  writer.on_query_reply(2, Tag{}, value_of(0));
  ASSERT_EQ(writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);
  ASSERT_EQ(writer.votes().count(), 0U);  // the tracker was reset for the propagate

  // Straggling query replies from ranks 3 and 4 arrive now.
  writer.on_query_reply(3, Tag::make(7, 7), value_of(9));
  writer.on_query_reply(4, Tag::make(7, 7), value_of(9));
  EXPECT_EQ(writer.votes().count(), 0U);          // not acks
  EXPECT_EQ(writer.prop_tag(), Tag::make(1, 1));  // and they cannot re-pick the tag
  EXPECT_EQ(writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);

  writer.on_propagate_ack(0);
  writer.on_propagate_ack(1);
  writer.on_propagate_ack(2);
  EXPECT_EQ(writer.advance(QUORUM, 1), Operation::Phase::DONE);
}

// (f) An aborted write must not leave its proposal number for the next write of the same handle to reuse. It is the
// shape of AbdProtocol.AbortedWriteDoesNotReuseItsProposalSeq in abd_test.cpp, for the classic client. The hazard
// is sharper here than under CAS-ABD: the classic replica acks unconditionally after the install attempt. A reused
// (seq, wid) carrying a different value would collect a full quorum of acks over mixed values. The replica still
// holding the old bytes of the aborted attempt refuses the not-strictly-greater install and acks anyway. The
// per-handle floor prevents it: the proposal is one past the larger of the query's max and the last proposal.
TEST(AbdClassicProtocol, AbortedWriteDoesNotReuseItsProposalSeq) {
  Sim sim(1);
  Operation writer;
  // Attempt 1: query {1,2,3} (all empty) -> proposal (1, 1)...
  writer.start(Operation::Kind::WRITE, 0, 1, 1, value_of(11));
  sim.query(writer, {1, 2, 3});
  ASSERT_EQ(writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);
  const Tag first = writer.prop_tag();
  ASSERT_EQ(first, Tag::make(1, 1));
  // ...its propagate reaches only replica 0 (which installs and acks), two short of the quorum. Then the deadline
  // fires and the handle gives up.
  sim.propagate(writer, {0});
  ASSERT_EQ(sim.replicas[0].tag(), first);
  ASSERT_NE(writer.phase(), Operation::Phase::DONE);
  writer.abort();

  // A late ack cannot resurrect the aborted attempt.
  writer.on_propagate_ack(1);
  EXPECT_EQ(writer.phase(), Operation::Phase::IDLE);

  // Attempt 2, same handle, different value, and a query quorum that misses replica 0: the wire tells it nothing
  // about attempt 1.
  writer.start(Operation::Kind::WRITE, 0, 2, 1, value_of(22));
  sim.query(writer, {1, 2, 3});
  ASSERT_EQ(writer.advance(QUORUM, 1), Operation::Phase::PROPAGATE);
  EXPECT_GT(writer.prop_tag().seq(), first.seq()) << "a writer reused an aborted attempt's proposal seq";

  // With the floor the retry carries a strictly greater tag, so it installs everywhere, replica 0 included. It
  // overwrites the (1,1)=11 of replica 0 instead of being refused yet acked under a reused (1,1)=22.
  sim.propagate(writer, {0, 1, 2});
  EXPECT_EQ(writer.advance(QUORUM, 1), Operation::Phase::DONE);
  for (const std::size_t rank : {0U, 1U, 2U}) {
    EXPECT_EQ(sim.replicas[rank].tag(), writer.prop_tag());
    EXPECT_EQ(sim.replicas[rank].value()[0], 22);
  }
}

// --- randomized concurrent histories and the linearizability check ---
// Writes are unique by their tags. The values need no pattern of their own, because the checker tracks tags
// directly. For an atomic register with unique writes these four conditions are sound but not complete. Anything
// they flag is a real violation.
// - Condition 0: tags are unique per write. It is the premise 1 to 3 rest on, so it is checked rather than assumed.
// - Condition 1: every read returns a written tag, or the initial Tag{}.
// - Condition 2: if operation A completes before operation B starts, a read B returns a tag >= the tag of A.
// - Condition 3: a read never returns a tag whose write started after the read ended.
//
// Two gaps, both deliberate. The checker is blind to values: it tracks tags only. A replica answering with the
// right tag and the wrong bytes would pass here; the targeted schedules above are what cover values. And
// condition 2 constrains only the edges that end at a read. Real-time order with a write as the target is
// unchecked, since the return value of a write carries no observation to contradict.
namespace {

/** `end` of a write that never completed: abandoned, or still in flight when the run ran out of steps. */
constexpr std::size_t NEVER = std::numeric_limits<std::size_t>::max();

struct HistoryEntry {
  std::size_t start, end;  // logical step stamps; end == NEVER: never completed
  bool is_write;
  Tag tag;  // write: the tag it installed; read: the tag it returned
};

void check_linearizable(const std::vector<HistoryEntry> &history) {
  std::map<std::uint64_t, const HistoryEntry *> writes;
  for (const auto &entry : history) {
    if (!entry.is_write) {
      continue;
    }
    // (0) tags are unique per write: the premise that makes 1 to 3 sound.
    ASSERT_FALSE(writes.contains(entry.tag.raw)) << "two writes picked the same tag";
    writes[entry.tag.raw] = &entry;
  }

  for (const auto &entry : history) {
    if (entry.is_write) {
      continue;
    }
    // (1) reads return real writes (or the initial value).
    ASSERT_TRUE(entry.tag == Tag{} || writes.contains(entry.tag.raw)) << "read returned a never-written tag";
    // (3) no reading from the future.
    if (entry.tag != Tag{}) {
      ASSERT_LT(writes.at(entry.tag.raw)->start, entry.end) << "read returned a tag written after it ended";
    }
  }

  // (2) real-time order respected between operations that do not overlap.
  for (const auto &earlier : history) {
    for (const auto &later : history) {
      if (earlier.end >= later.start || later.is_write) {
        continue;  // only the edges that end at a read are constrained
      }
      // A completed write and a completed read constrain a later read identically: both leave their tag durable at
      // a quorum. The read does it through its write-back, or through the unanimity that licensed the fast path.
      ASSERT_GE(later.tag.raw, earlier.tag.raw) << "new-old inversion (completed op then older read)";
    }
  }
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one random schedule is explored in one body
TEST(AbdClassicProtocol, RandomizedSchedulesLinearize) {
  // 200 seeds keep the suite fast.
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 generator(seed);
    Sim sim(1);
    std::size_t clock = 0;
    std::vector<HistoryEntry> history;

    struct Client {
      Operation operation;
      std::uint16_t wid{};
      std::optional<HistoryEntry> pending;
      std::vector<std::size_t> unqueried, unpropagated;  // ranks not yet delivered
    };

    std::vector<Client> clients(3);
    for (std::size_t index = 0; index < clients.size(); ++index) {
      clients[index].wid = static_cast<std::uint16_t>(index + 1);
    }
    std::uint64_t next_op_id = 1;
    std::uniform_int_distribution<std::size_t> pick_client(0, clients.size() - 1);
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<int> give_up(0, 7);  // a write gives up at 1 propagate step in 8

    for (int step = 0; step < 400; ++step) {
      auto &client = clients[pick_client(generator)];
      auto &operation = client.operation;

      // A client between operations records the one it completed, then starts the next.
      if (operation.phase() == Operation::Phase::IDLE || operation.phase() == Operation::Phase::DONE) {
        if (operation.phase() == Operation::Phase::DONE && client.pending) {
          client.pending->end = ++clock;
          client.pending->tag = client.pending->is_write ? operation.prop_tag() : operation.max_tag();
          history.push_back(*client.pending);
          client.pending.reset();
        }

        const bool write = coin(generator) == 1;
        operation.start(write ? Operation::Kind::WRITE : Operation::Kind::READ, 0, next_op_id++, 1,
                        write ? value_of(static_cast<std::uint8_t>(step)) : std::span<const std::uint8_t>{});
        client.pending = HistoryEntry{++clock, 0, write, Tag{}};
        client.unqueried = {0, 1, 2, 3, 4};
        client.unpropagated = {0, 1, 2, 3, 4};
        continue;
      }

      // A write's deadline fires mid-propagate, the handle moves on, and the same Operation object writes again
      // later, which exercises the proposal floor. It is recorded like any write still in flight, with end == NEVER,
      // so it constrains nothing. That is what it is: a tag that may be out there, attached to no completed operation.
      if (operation.phase() == Operation::Phase::PROPAGATE && operation.kind() == Operation::Kind::WRITE
          && give_up(generator) == 0) {
        client.pending->end = NEVER;
        client.pending->tag = operation.prop_tag();
        history.push_back(*client.pending);
        client.pending.reset();
        operation.abort();
        continue;
      }

      // One message of the current phase is delivered, at a rank picked at random. Half the time the rank stays in
      // its list, so the message can be delivered there again.
      if (operation.phase() == Operation::Phase::QUERY && !client.unqueried.empty()) {
        std::uniform_int_distribution<std::size_t> pick(0, client.unqueried.size() - 1);
        const std::size_t slot = pick(generator);
        const std::size_t rank = client.unqueried[slot];
        if (coin(generator) == 0) {
          client.unqueried.erase(client.unqueried.begin() + static_cast<long>(slot));
        }
        operation.on_query_reply(rank, sim.replicas[rank].tag(), sim.replicas[rank].value());
        (void) operation.advance(QUORUM, client.wid);
      } else if (operation.phase() == Operation::Phase::PROPAGATE && !client.unpropagated.empty()) {
        std::uniform_int_distribution<std::size_t> pick(0, client.unpropagated.size() - 1);
        const std::size_t slot = pick(generator);
        const std::size_t rank = client.unpropagated[slot];
        if (coin(generator) == 0) {
          client.unpropagated.erase(client.unpropagated.begin() + static_cast<long>(slot));
        }
        sim.replicas[rank].install(operation.prop_tag(), operation.prop_value());
        operation.on_propagate_ack(rank);
        (void) operation.advance(QUORUM, client.wid);
      }
    }

    // Drain what the step budget cut off. A client only flushes its history entry the next time it is scheduled, so
    // every client is still holding one here. A completed write left unflushed, whose tag a read already returned,
    // would look like a read of a never-written tag.
    for (auto &client : clients) {
      if (!client.pending) {
        continue;
      }
      if (client.operation.phase() == Operation::Phase::DONE) {
        client.pending->end = ++clock;
        client.pending->tag = client.pending->is_write ? client.operation.prop_tag() : client.operation.max_tag();
        history.push_back(*client.pending);
      } else if (client.pending->is_write && client.operation.phase() == Operation::Phase::PROPAGATE) {
        // Still in flight, but it has a tag and may already have installed it somewhere. Record it so reads that saw
        // it resolve, with end == NEVER so it constrains nothing in real-time order (it never completed).
        client.pending->end = NEVER;
        client.pending->tag = client.operation.prop_tag();
        history.push_back(*client.pending);
      }
      // Anything else is left out, being invisible to the checker: an unfinished read, or a write still in QUERY (no
      // tag picked, nothing installed).
      client.pending.reset();
    }

    // A schedule that completes almost nothing would satisfy the checker vacuously. This only fires if the state
    // machine stops making progress.
    ASSERT_GE(history.size(), 20U) << "seed " << seed << ": schedule made no progress";
    check_linearizable(history);
    if (::testing::Test::HasFatalFailure()) {
      GTEST_FAIL() << "seed " << seed;
    }
  }
}

// --- the rank order ---
// The rank is the node's position. The cluster numbers every process from the peer list sorted by (IP, port), so
// the example computes nothing of its own. Driven here over a hand-built cluster, with no Commpass instance and no
// wire.

namespace {

/** The name of the node at `rank`; the local process reads as "<local>". */
std::string rank_name(const commpass::system::Cluster &cluster, std::size_t rank) {
  const commpass::net::Position position{static_cast<std::uint16_t>(rank)};
  return position == cluster.self() ? std::string("<local>") : cluster.peer_entry(position).name;
}

}  // namespace

// Two processes per host: the order is the (IP, port) tuple sort, so co-hosted twins get distinct, adjacent ranks
// in port order. That includes the local process, which here is the higher-port half of the 127.0.0.1 pair.
TEST(AbdClassicRank, OrderSortsByIpPortTuple) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  commpass::system::Cluster cluster{std::string("lo")};
  cluster.local().set_port(commpass::constants::DEFAULT_PORT + 1);
  // Listed out of rank order, twins first, so the list order cannot pass for the tuple order by accident.
  test_support::assign_positions(cluster,
                                 {{.name = "twin-hi", .ip = "10.1.2.4", .port = commpass::constants::DEFAULT_PORT + 1},
                                  {.name = "host-twin", .ip = "127.0.0.1", .port = commpass::constants::DEFAULT_PORT},
                                  {.name = "twin-lo", .ip = "10.1.2.4", .port = commpass::constants::DEFAULT_PORT},
                                  {.name = "low", .ip = "10.1.2.3", .port = commpass::constants::DEFAULT_PORT}});

  ASSERT_EQ(cluster.size(), 5U) << "five processes, four of them co-hosted in pairs";
  EXPECT_EQ(rank_name(cluster, 0), "low");
  EXPECT_EQ(rank_name(cluster, 1), "twin-lo") << "the lower port of the 10.1.2.4 pair";
  EXPECT_EQ(rank_name(cluster, 2), "twin-hi") << "the higher port of the same host";
  EXPECT_EQ(rank_name(cluster, 3), "host-twin") << "127.0.0.1 on the lower port";
  EXPECT_EQ(rank_name(cluster, 4), "<local>") << "the local process holds the higher port of its host";
}

// --- the replica set ---
// The mixed-workload runner splits the peer list into the first S servers and the client processes behind them.
// The servers host the replica and never issue operations. The split itself needs no network: it is a prefix of
// the peer list, by name.

TEST(AbdClassicServing, ReplicaSetIsThePeerListPrefix) {
  const commpass::Commpass::RemoteNodesList peers{{"s1", "10.0.0.1"},
                                                  {"s2", "10.0.0.2"},
                                                  {"s3", "10.0.0.3"},
                                                  {"c01", "10.0.0.4:13300"},
                                                  {"c02", "10.0.0.4:13301"}};
  const auto servers = server_names(peers, 3);
  EXPECT_EQ(servers, (std::vector<std::string>{"s1", "s2", "s3"}));

  // List order, not rank order. The address text, port or no port, never enters the decision: the two co-hosted
  // clients are clients because of where they sit in the list.
  for (const std::string name : {"s1", "s2", "s3"}) {
    EXPECT_TRUE(is_server(servers, name)) << name;
  }
  for (const std::string name : {"c01", "c02", "unknown"}) {
    EXPECT_FALSE(is_server(servers, name)) << name;
  }

  // Degenerate counts stay total (the runner is what rejects them).
  EXPECT_TRUE(server_names(peers, 0).empty());
  EXPECT_EQ(server_names(peers, peers.size() + 4).size(), peers.size());
}

// A process outside the replica set hosts nothing: it does not answer its own query. Its receive path applies the
// same gate to a QUERY from the wire (both read `serves()`). The serving handle here is its own quorum and
// completes without a packet. A non-serving one cannot even collect the first vote, so its operation stays in the
// query phase, waiting for the votes of the servers.
//
// The bystander's replica set names a real other node: a second process on the loopback. A remote is a peer of the
// list, numbered before discovery, so it cannot be fabricated after init. The second process joins discovery and
// then does nothing. It never votes, which is the point: the bystander's query goes out to it and stays unanswered.
// A handle whose servers match nothing in the cluster throws `std::runtime_error` at construction (see
// NonServerWithNoReachableServerIsRefused). This test is about the serving split, not about that throw.
TEST(AbdClassicServing, NonServerDoesNotAnswerItsOwnQuery) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const commpass::Commpass::RemoteNodesList peers{{"solo", "127.0.0.1"}, {"s2", "127.0.0.1:13345"}};
  test_support::Child silent = test_support::spawn([&] {
    const commpass::Commpass second = commpass::Commpass::init(
        "lo", peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::UDP, .port = 13345});
    std::this_thread::sleep_for(std::chrono::seconds(3));  // discovered, serving nothing
    return 0;
  });

  auto instance =
      commpass::Commpass::init("lo", peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::UDP});
  const std::string self = instance.local_system().name();
  ASSERT_EQ(self, "solo");
  ASSERT_EQ(instance.cluster().remotes().size(), 1U) << "s2 joined discovery";

  AtomicRegister<std::uint16_t> server(instance, {self});
  EXPECT_TRUE(server.serves());
  EXPECT_EQ(server.replicas(), 1U) << "the replica set is this node alone";
  bool read_done = false;
  server.read([&](std::uint16_t value) {
    read_done = true;
    EXPECT_EQ(value, 0U);
  });
  EXPECT_TRUE(read_done) << "a quorum of one serves itself, without a wire";
  EXPECT_FALSE(server.in_flight());

  // The same node, told the other node is the replica set: its local replica must not vote, so the operation stays
  // in the query phase. In a real run the votes come from the servers, over the wire; here that server never answers.
  AtomicRegister<std::uint16_t> bystander(instance, {"s2"});
  EXPECT_FALSE(bystander.serves());
  EXPECT_EQ(bystander.replicas(), 1U) << "the one listed server is a node of this cluster";
  bool fired = false;
  bystander.read([&](std::uint16_t) { fired = true; });
  EXPECT_FALSE(fired) << "a non-server answered its own query";
  EXPECT_TRUE(bystander.in_flight());

  EXPECT_EQ(test_support::wait_exit(silent, 10s), 0) << test_support::drain(silent);
}

// A server list naming nobody in this cluster (a typo, a list from another deployment) would give quorum() == 1
// with nobody able to vote for it. Every operation would hang in the query phase forever, with nothing logged. The
// constructor throws `std::runtime_error` on such a list, before it registers the receive routine.
TEST(AbdClassicServing, NonServerWithNoReachableServerIsRefused) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }
  auto instance = commpass::Commpass::init("lo", {{"solo", "127.0.0.1"}});
  try {
    const AtomicRegister<std::uint16_t> orphan(instance, {"a-server-elsewhere"});
    FAIL() << "a handle whose servers are in no cluster must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), "ABD classic: no listed server is in this cluster");
  }

  // The controls. An empty list throws the same way: it is what server_names(peers, 0) hands over. The local node
  // alone is a legal replica set. So the gate is about reachability, not about list length.
  const std::vector<std::string> nobody;
  EXPECT_THROW(const AtomicRegister<std::uint16_t> empty_set(instance, nobody), std::runtime_error);
  const std::vector<std::string> just_me{instance.local_system().name()};
  const AtomicRegister<std::uint16_t> legal(instance, just_me);
  EXPECT_TRUE(legal.serves());
}

// --- the latency dump ---
// Byte for byte the CSV examples/abd_ycsb.cpp writes. The two runners share the writer
// (examples/protocols/latency_dump.h) so that one parser reads both without a special case.
TEST(AbdClassicDump, CsvIsTheYcsbFormat) {
  EXPECT_EQ(bench::DUMP_HEADER, "kind,us");

  const std::filesystem::path dir = std::filesystem::path(::testing::TempDir()) / "abd-classic-dump-test";
  std::filesystem::remove_all(dir);  // a stale file from a previous run proves nothing

  // Values that are exact in binary, so the two-decimal rounding is not what is under test here.
  const std::vector<bench::Sample> samples{{'g', 1.5}, {'u', 12.25}, {'g', 0.0}};
  ASSERT_TRUE(bench::write_latency_dump(dir.string(), "node-7", samples))
      << "the writer must create the directory it was given";

  const std::filesystem::path path = dir / "node-7.csv";
  ASSERT_TRUE(std::filesystem::exists(path)) << path;
  const std::ifstream stream(path);
  std::stringstream body;
  body << stream.rdbuf();
  EXPECT_EQ(body.str(), "kind,us\ng,1.50\nu,12.25\ng,0.00\n");

  std::filesystem::remove_all(dir);
}
