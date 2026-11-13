// Protocol tests for Active Disk Paxos in examples/protocols/active_disk_paxos_core.h. The rules of the paper's Fig. 3
// and the specialized APPLY of Fig. 2 are exercised directly. The randomized schedules mix reads that try the fast
// survey first with reads that do not. The protocol is exercised through the real `Operation`
// state machine, the one the register handle drives, against in-memory replica slots that serve the primitive
// compare-and-swap. Hand-built schedules cover the retried write that must not be applied twice and the refresh (a
// settled competitor, an unsettled one, the cap). Others cover the catch-up of a retry after a backoff, the landing
// prediction under a slow replica and the tag floor.
// Randomized schedules follow, with stale requests that land after their round closed, validated by a linearizability
// check over the tags. The tests at the bottom drive the real AtomicRegister over the real registers::Register on the
// single-node cluster, which needs no wire.
#include "active_disk_paxos_core.h"
#include "privilege.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using active_disk_paxos::Floors;
using active_disk_paxos::Operation;
using active_disk_paxos::Request;
using active_disk_paxos::Slot;
using active_disk_paxos::State;
using active_disk_paxos::Verdict;
using commpass::registers::Tag;

namespace rules = active_disk_paxos::rules;

namespace {

using Value = std::uint32_t;
using Word = Slot<Value>;

/** A rank of writer `wid` with counter `counter`, as raw bits. */
std::uint64_t rank_of(std::uint64_t counter, std::uint16_t wid) {
  return Tag::make(counter, wid).raw;
}

}  // namespace

// --- the rules of Fig. 3 and Fig. 2 ---

TEST(ActiveDiskPaxosRules, ReadRaisesOnlyTheReadRank) {
  const Word slot{rank_of(3, 1), rank_of(2, 1), 9, 42};
  const Word raised = rules::after_read(slot, rank_of(5, 2));
  EXPECT_EQ(raised.read_rank, rank_of(5, 2));
  EXPECT_EQ(raised.write_rank, slot.write_rank);
  EXPECT_EQ(raised.value_tag, 9U);
  EXPECT_EQ(raised.value, 42U);

  // A lower rank leaves the slot as it is: `if (x.rR < r) x.rR = r`.
  const Word kept = rules::after_read(slot, rank_of(1, 2));
  EXPECT_TRUE(active_disk_paxos::same_bytes(kept, slot));
  EXPECT_TRUE(rules::read_answered(raised, rank_of(5, 2)));
  EXPECT_FALSE(rules::read_answered(slot, rank_of(5, 2)));
}

TEST(ActiveDiskPaxosRules, WriteAcknowledgesIffNoHigherReadAndNoEqualOrHigherWrite) {
  const std::uint64_t rank = rank_of(5, 1);
  // `x.rR <= r` and `x.wR < r`.
  EXPECT_TRUE(rules::write_allowed(Word{rank, rank_of(4, 2), 0, 0}, rank));
  EXPECT_TRUE(rules::write_allowed(Word{rank_of(4, 3), rank_of(4, 2), 0, 0}, rank));
  EXPECT_FALSE(rules::write_allowed(Word{rank_of(6, 0), 0, 0, 0}, rank));     // a higher rr-read came first
  EXPECT_FALSE(rules::write_allowed(Word{rank, rank_of(6, 0), 0, 0}, rank));  // a higher rr-write came first
  EXPECT_FALSE(rules::write_allowed(Word{rank, rank, 0, 0}, rank));  // the equal rank is refused by the procedure

  const Word written = rules::after_write(Word{rank, 0, 0, 0}, rank, State<Value>{77, 5});
  EXPECT_EQ(written.read_rank, rank);
  EXPECT_EQ(written.write_rank, rank);
  EXPECT_EQ(written.value_tag, 77U);
  EXPECT_EQ(written.value, 5U);
}

TEST(ActiveDiskPaxosRules, VerdictReadsTheObservedSlot) {
  const std::uint64_t rank = rank_of(5, 1);
  // The writer's own rank in the write rank: its swap landed (ranks are unique per writer).
  EXPECT_EQ(rules::write_verdict(Word{rank_of(9, 0), rank, 0, 0}, rank), Verdict::ACK);
  EXPECT_EQ(rules::write_verdict(Word{rank_of(6, 0), 0, 0, 0}, rank), Verdict::NACK);
  EXPECT_EQ(rules::write_verdict(Word{0, rank_of(7, 2), 0, 0}, rank), Verdict::NACK);
  EXPECT_EQ(rules::write_verdict(Word{rank, rank_of(4, 2), 0, 0}, rank), Verdict::RETRY);
}

TEST(ActiveDiskPaxosRules, ApplyIsIdempotentForWritesAndNeutralForReads) {
  const State<Value> initial{};
  const State<Value> first = rules::apply(initial, true, 10, Value{1});
  EXPECT_EQ(first.tag, 10U);
  EXPECT_EQ(first.value, 1U);
  // The same write again: already in the history, the state stays.
  EXPECT_EQ(rules::apply(first, true, 10, Value{1}).tag, 10U);
  // An older write over a newer state is absorbed: it is linearized before the newer one.
  const State<Value> newer = rules::apply(first, true, 20, Value{2});
  EXPECT_EQ(rules::apply(newer, true, 10, Value{1}).value, 2U);
  // A read changes nothing.
  EXPECT_EQ(rules::apply(newer, false, 0, Value{9}).value, 2U);
}

TEST(ActiveDiskPaxosRules, QuorumIsTheMajority) {
  EXPECT_EQ(rules::quorum(1), 1U);
  EXPECT_EQ(rules::quorum(3), 2U);
  EXPECT_EQ(rules::quorum(5), 3U);
  EXPECT_EQ(rules::quorum(7), 4U);
}

// --- the state machine over simulated replicas ---

namespace {

/**
 * Replica slots that serve the primitive compare-and-swap of the library: swap iff the slot holds `expected`, and
 * always report the slot as it was. Every install is watched for the invariant the tags rest on (one tag names one
 * value) and for the monotone ranks the verdicts rest on.
 */
struct Cluster {
  explicit Cluster(std::size_t replicas) : slots(replicas) {}

  std::vector<Word> slots;
  std::map<std::uint64_t, Value> tag_values;
  bool tag_value_conflict{false};
  bool rank_went_down{false};

  Word cas(std::size_t replica, const Word &expected, const Word &desired) {
    const Word prior = slots[replica];
    if (active_disk_paxos::same_bytes(prior, expected)) {
      if (desired.read_rank < prior.read_rank || desired.write_rank < prior.write_rank) {
        rank_went_down = true;
      }
      const auto [position, fresh] = tag_values.try_emplace(desired.value_tag, desired.value);
      if (!fresh && position->second != desired.value) {
        tag_value_conflict = true;
      }
      slots[replica] = desired;
    }
    return prior;
  }
};

/** One client of the simulation: a handle's known slots and floors, and the operation it runs. */
struct Client {
  Client(std::uint16_t client_wid, std::size_t replicas) : wid(client_wid), known(replicas) {}

  std::uint16_t wid;
  std::vector<Word> known;
  Floors floors;
  std::optional<Operation<Value>> operation;
  std::vector<Request<Value>> round;                  ///< requests of the open round not delivered yet
  std::vector<std::pair<std::size_t, Word>> answers;  ///< answers of the open round
  std::size_t backing_off{0};                         ///< scheduling turns left before the next attempt
};

/** Open the next round of `client`: its requests go in flight. */
void open_round(Client &client) {
  client.round = client.operation->round();
  client.answers.clear();
}

/** Deliver `request` and keep its answer for the open round. */
void deliver(Cluster &cluster, Client &client, const Request<Value> &request) {
  client.answers.emplace_back(request.replica, cluster.cas(request.replica, request.expected, request.desired));
}

/** Close the round: feed its answers, then step the attempt the way the driver does. */
void close_round(Client &client, std::vector<Request<Value>> &stale, std::size_t backoff_turns) {
  for (const auto &[replica, observed] : client.answers) {
    client.operation->answer(replica, observed);
  }
  // What was not delivered stays in the network: it may still land later, with nobody waiting for its answer.
  stale.insert(stale.end(), client.round.begin(), client.round.end());
  client.round.clear();
  client.answers.clear();
  client.operation->end_round();
  if (client.operation->phase() == Operation<Value>::Phase::ABORTED) {
    client.backing_off = backoff_turns + 1;
  } else if (client.operation->phase() != Operation<Value>::Phase::COMMITTED) {
    open_round(client);
  }
}

/** Run `client`'s operation to its end, delivering every request in order: a schedule with no interference. */
void run_alone(Cluster &cluster, Client &client) {
  std::vector<Request<Value>> stale;
  open_round(client);
  while (client.operation->phase() != Operation<Value>::Phase::COMMITTED) {
    if (client.operation->phase() == Operation<Value>::Phase::ABORTED) {
      client.operation->begin_attempt();
      open_round(client);
    }
    for (const Request<Value> &request : client.round) {
      deliver(cluster, client, request);
    }
    client.round.clear();
    close_round(client, stale, 0);
  }
}

/** Run the current attempt of `client` through rr-read, every request delivered; its rr-write round is then open. */
void run_until_write_phase(Cluster &cluster, Client &client, std::vector<Request<Value>> &stale) {
  open_round(client);
  while (client.operation->phase() == Operation<Value>::Phase::RANKED_READ) {
    for (const Request<Value> &request : client.round) {
      deliver(cluster, client, request);
    }
    client.round.clear();
    close_round(client, stale, 0);
  }
}

/** Deliver the request of the open round that goes to `replica`, and that one alone. */
void deliver_only(Cluster &cluster, Client &client, std::size_t replica) {
  for (auto position = client.round.begin(); position != client.round.end(); ++position) {
    if (position->replica == replica) {
      deliver(cluster, client, *position);
      client.round.erase(position);
      return;
    }
  }
  FAIL() << "no request to replica " << replica << " in the open round";
}

/** Deliver every request of the open round, then close it. */
void deliver_all_and_close(Cluster &cluster, Client &client, std::vector<Request<Value>> &stale) {
  for (const Request<Value> &request : client.round) {
    deliver(cluster, client, request);
  }
  client.round.clear();
  close_round(client, stale, 0);
}

/**
 * Run the operation of `client` to its end with `slow` as the slow replica. Each round closes on the others' answers.
 * The request to `slow` lands only after that, and nobody reads its answer. Returns the rounds it took.
 */
std::size_t run_with_slow_replica(Cluster &cluster, Client &client, std::size_t slow) {
  std::size_t rounds = 0;
  open_round(client);
  while (client.operation->phase() == Operation<Value>::Phase::RANKED_READ
         || client.operation->phase() == Operation<Value>::Phase::RANKED_WRITE) {
    std::vector<Request<Value>> late;
    for (const Request<Value> &request : client.round) {
      if (request.replica == slow) {
        late.push_back(request);
      } else {
        deliver(cluster, client, request);
      }
    }
    client.round.clear();
    std::vector<Request<Value>> stale;
    close_round(client, stale, 0);
    ++rounds;
    for (const Request<Value> &request : late) {
      (void) cluster.cas(request.replica, request.expected, request.desired);
    }
  }
  return rounds;
}

/** Run the operation of `client` to its end, every round delivered to `replicas` alone. */
void run_on(Cluster &cluster, Client &client, const std::vector<std::size_t> &replicas,
            std::vector<Request<Value>> &stale) {
  open_round(client);
  while (client.operation->phase() == Operation<Value>::Phase::RANKED_READ
         || client.operation->phase() == Operation<Value>::Phase::RANKED_WRITE) {
    for (const std::size_t replica : replicas) {
      deliver_only(cluster, client, replica);
    }
    close_round(client, stale, 0);
  }
}

}  // namespace

TEST(ActiveDiskPaxosProtocol, AloneAWriteTakesTwoRoundsAndAReadReturnsIt) {
  Cluster cluster(3);
  Client writer(1, 3);
  writer.operation.emplace(true, Value{42}, writer.wid, writer.known, writer.floors);
  run_alone(cluster, writer);
  EXPECT_EQ(writer.operation->attempts(), 1U);
  EXPECT_NE(writer.operation->write_tag(), 0U);
  for (const Word &slot : cluster.slots) {
    EXPECT_EQ(slot.value, 42U);
    EXPECT_EQ(slot.write_rank, writer.operation->rank());
  }

  Client reader(2, 3);
  reader.operation.emplace(false, Value{}, reader.wid, reader.known, reader.floors);
  run_alone(cluster, reader);
  EXPECT_EQ(reader.operation->target().value, 42U);
  EXPECT_EQ(reader.operation->target().tag, writer.operation->write_tag());
}

TEST(ActiveDiskPaxosProtocol, AHigherReadRankAbortsALowerWrite) {
  Cluster cluster(3);
  Client low(1, 3);
  Client high(2, 3);
  high.floors.rank_counter = 10;  // high's ranks start above low's

  // low runs its rr-read to the end.
  std::vector<Request<Value>> stale;
  low.operation.emplace(true, Value{1}, low.wid, low.known, low.floors);
  run_until_write_phase(cluster, low, stale);
  ASSERT_EQ(low.operation->phase(), Operation<Value>::Phase::RANKED_WRITE);

  // The rr-read of `high` lands everywhere before the rr-write of `low`, so Fig. 3 must now refuse the lower rank.
  // Its first swaps miss, since its seeds are the initial slot, so it takes a second round.
  high.operation.emplace(false, Value{}, high.wid, high.known, high.floors);
  run_until_write_phase(cluster, high, stale);
  ASSERT_EQ(high.operation->phase(), Operation<Value>::Phase::RANKED_WRITE);
  for (const Word &slot : cluster.slots) {
    ASSERT_EQ(slot.read_rank, high.operation->rank());
  }

  for (const Request<Value> &request : low.round) {
    deliver(cluster, low, request);
  }
  low.round.clear();
  close_round(low, stale, 0);
  EXPECT_EQ(low.operation->phase(), Operation<Value>::Phase::ABORTED);
  for (const Word &slot : cluster.slots) {
    EXPECT_EQ(slot.write_rank, 0U) << "a refused rr-write left a value";
  }
}

// The schedule the compressed state exists for. A write commits at a minority and aborts; a reader adopts it and
// returns it; another write overwrites it; then the first write retries. Applying it again would make the register go
// back to its value after a read already saw the newer one. The tag rule absorbs the retry instead.
TEST(ActiveDiskPaxosProtocol, ARetriedWriteIsNotAppliedTwice) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client first(1, 3);
  Client reader(2, 3);
  Client second(3, 3);
  reader.floors.rank_counter = 10;
  second.floors.rank_counter = 20;

  // `first` rr-reads everywhere, then its rr-write lands at replica 0 only.
  first.operation.emplace(true, Value{111}, first.wid, first.known, first.floors);
  run_until_write_phase(cluster, first, stale);
  deliver_only(cluster, first, 0);

  // `reader` rr-reads at {0, 1}: the highest write rank is first's, at replica 0. It writes the pair back and returns
  // it. Replica 1 now carries reader's read rank, which refuses first's rr-write there.
  reader.operation.emplace(false, Value{}, reader.wid, reader.known, reader.floors);
  run_on(cluster, reader, {0, 1}, stale);
  ASSERT_EQ(reader.operation->phase(), Operation<Value>::Phase::COMMITTED);
  EXPECT_EQ(reader.operation->target().value, 111U);

  // first's rr-write reaches replica 1, which refuses: the attempt aborts with its value out there.
  deliver_only(cluster, first, 1);
  close_round(first, stale, 0);
  ASSERT_EQ(first.operation->phase(), Operation<Value>::Phase::ABORTED);

  // `second` writes 222 over it, at {1, 2}.
  second.operation.emplace(true, Value{222}, second.wid, second.known, second.floors);
  run_on(cluster, second, {1, 2}, stale);
  ASSERT_EQ(second.operation->phase(), Operation<Value>::Phase::COMMITTED);
  EXPECT_GT(second.operation->write_tag(), first.operation->write_tag());

  // first retries, aborting again while its rank is below second's. Its rr-read finds second's newer tag, so its
  // write is absorbed rather than applied again.
  first.operation->begin_attempt();
  run_alone(cluster, first);
  ASSERT_EQ(first.operation->phase(), Operation<Value>::Phase::COMMITTED);
  EXPECT_EQ(first.operation->target().value, 222U);

  Client late_reader(4, 3);
  late_reader.floors.rank_counter = 100;
  late_reader.operation.emplace(false, Value{}, late_reader.wid, late_reader.known, late_reader.floors);
  run_alone(cluster, late_reader);
  EXPECT_EQ(late_reader.operation->target().value, 222U) << "the register went back to an overwritten value";
}

// The refresh. Another client finished a write on the key with a higher rank: every slot is settled. The rr-read
// meets that rank, so the attempt is doomed, but nobody competes. It restarts at once above the rank it saw, with no
// abort, and the operation ends in the next two rounds.
TEST(ActiveDiskPaxosProtocol, ASettledHigherRankRefreshesAtOnce) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client earlier(1, 3);
  earlier.floors.rank_counter = 10;
  earlier.operation.emplace(true, Value{5}, earlier.wid, earlier.known, earlier.floors);
  run_alone(cluster, earlier);
  ASSERT_EQ(earlier.operation->phase(), Operation<Value>::Phase::COMMITTED);

  Client late(2, 3);  // its ranks start at 1, below earlier's
  late.operation.emplace(false, Value{}, late.wid, late.known, late.floors);
  ASSERT_LT(late.operation->rank(), earlier.operation->rank());
  open_round(late);
  deliver_all_and_close(cluster, late, stale);
  ASSERT_EQ(late.operation->phase(), Operation<Value>::Phase::RANKED_READ) << "a settled competitor is no duel";
  EXPECT_EQ(late.operation->refreshes(), 1U);
  EXPECT_EQ(late.operation->attempts(), 2U);
  EXPECT_GT(Tag{late.operation->rank()}.seq(), Tag{earlier.operation->rank()}.seq())
      << "the new rank jumps above the rank the attempt saw";

  std::size_t rounds = 0;
  while (late.operation->phase() != Operation<Value>::Phase::COMMITTED) {
    ASSERT_NE(late.operation->phase(), Operation<Value>::Phase::ABORTED);
    deliver_all_and_close(cluster, late, stale);
    ++rounds;
  }
  EXPECT_EQ(rounds, 2U) << "the first round refreshed every seed";
  EXPECT_EQ(late.operation->target().value, 5U);
}

// A competitor between its rr-read and its rr-write is a real duel: the slots carry its read rank above their write
// rank. The doomed attempt aborts, to back off, and sends no write round.
TEST(ActiveDiskPaxosProtocol, AnUnsettledHigherRankAbortsWithoutARefresh) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client competitor(1, 3);
  competitor.floors.rank_counter = 10;
  competitor.operation.emplace(true, Value{5}, competitor.wid, competitor.known, competitor.floors);
  run_until_write_phase(cluster, competitor, stale);
  ASSERT_EQ(competitor.operation->phase(), Operation<Value>::Phase::RANKED_WRITE);

  Client late(2, 3);
  late.operation.emplace(false, Value{}, late.wid, late.known, late.floors);
  open_round(late);
  deliver_all_and_close(cluster, late, stale);
  EXPECT_EQ(late.operation->phase(), Operation<Value>::Phase::ABORTED);
  EXPECT_EQ(late.operation->refreshes(), 0U);
  for (const Word &slot : cluster.slots) {
    EXPECT_EQ(slot.write_rank, 0U);
  }
}

// The refreshes of one operation are capped. A writer finishes above the attempt's rank between every two of its
// rounds; past `MAX_REFRESHES` refreshes, the doomed attempt aborts and backs off.
TEST(ActiveDiskPaxosProtocol, RefreshesStopAtTheirCap) {
  constexpr std::uint64_t cap = Operation<Value>::MAX_REFRESHES;
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client steady(1, 3);
  Client late(2, 3);
  late.operation.emplace(false, Value{}, late.wid, late.known, late.floors);
  open_round(late);
  for (std::uint64_t refresh = 0; refresh <= cap; ++refresh) {
    steady.floors.rank_counter = Tag{late.operation->rank()}.seq() + 1;
    steady.operation.emplace(true, static_cast<Value>(refresh + 1), steady.wid, steady.known, steady.floors);
    run_alone(cluster, steady);
    deliver_all_and_close(cluster, late, stale);
    if (refresh < cap) {
      ASSERT_EQ(late.operation->phase(), Operation<Value>::Phase::RANKED_READ) << "refresh " << refresh;
      ASSERT_EQ(late.operation->refreshes(), refresh + 1);
    }
  }
  EXPECT_EQ(late.operation->phase(), Operation<Value>::Phase::ABORTED);
  EXPECT_EQ(late.operation->refreshes(), cap);
  EXPECT_EQ(late.operation->attempts(), cap + 1);
}

// The catch-up. A competitor keeps a key busy, operation after operation, while another client backs off. The retry's
// rank comes from a view one backoff old, so its first round is doomed by the competitor's operation in progress, an
// unsettled slot. It catches up instead of backing off again. Its new rank is two counters above what it saw, so it
// is above the competitor's next rank, though the competitor holds the higher writer id. It then wins the key.
TEST(ActiveDiskPaxosProtocol, ARetryCatchesUpWithACompetitorThatKeepsTheKeyBusy) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client busy(2, 3);  // the higher writer id: a tie of rank counters goes to it
  Client retry(1, 3);
  for (Value value = 1; value <= 3; ++value) {
    busy.operation.emplace(true, value, busy.wid, busy.known, busy.floors);
    run_alone(cluster, busy);
  }

  // The first attempt of `retry` meets an operation of `busy` in progress: a duel, so it aborts to back off.
  busy.operation.emplace(true, Value{4}, busy.wid, busy.known, busy.floors);
  run_until_write_phase(cluster, busy, stale);
  retry.operation.emplace(true, Value{70}, retry.wid, retry.known, retry.floors);
  open_round(retry);
  deliver_all_and_close(cluster, retry, stale);
  ASSERT_EQ(retry.operation->phase(), Operation<Value>::Phase::ABORTED);

  // While it backs off, `busy` finishes that operation and runs four more, then starts another.
  deliver_all_and_close(cluster, busy, stale);
  ASSERT_EQ(busy.operation->phase(), Operation<Value>::Phase::COMMITTED);
  for (Value value = 5; value <= 8; ++value) {
    busy.operation.emplace(true, value, busy.wid, busy.known, busy.floors);
    run_alone(cluster, busy);
  }
  busy.operation.emplace(true, Value{9}, busy.wid, busy.known, busy.floors);
  run_until_write_phase(cluster, busy, stale);

  // The retry after the backoff is doomed by that operation, unsettled, and catches up at once.
  retry.operation->begin_attempt();
  open_round(retry);
  deliver_all_and_close(cluster, retry, stale);
  ASSERT_EQ(retry.operation->phase(), Operation<Value>::Phase::RANKED_READ) << "a stale retry catches up";
  EXPECT_EQ(retry.operation->catch_ups(), 1U);
  EXPECT_EQ(retry.operation->refreshes(), 1U) << "a catch-up counts among the immediate restarts";

  // `busy` finishes, then starts its next operation at once, without having seen the new rank, and its rr-read lands.
  deliver_all_and_close(cluster, busy, stale);
  ASSERT_EQ(busy.operation->phase(), Operation<Value>::Phase::COMMITTED);
  busy.operation.emplace(true, Value{10}, busy.wid, busy.known, busy.floors);
  run_until_write_phase(cluster, busy, stale);
  EXPECT_LT(busy.operation->rank(), retry.operation->rank()) << "the catch-up is above the competitor's next rank";

  // The retry is not doomed by that lower rank: it commits, and the competitor's rr-write is refused.
  while (retry.operation->phase() != Operation<Value>::Phase::COMMITTED) {
    ASSERT_NE(retry.operation->phase(), Operation<Value>::Phase::ABORTED);
    deliver_all_and_close(cluster, retry, stale);
  }
  EXPECT_EQ(retry.operation->attempts(), 3U);
  deliver_all_and_close(cluster, busy, stale);
  EXPECT_EQ(busy.operation->phase(), Operation<Value>::Phase::ABORTED);

  Client reader(3, 3);
  reader.floors.rank_counter = 100;
  reader.operation.emplace(false, Value{}, reader.wid, reader.known, reader.floors);
  run_alone(cluster, reader);
  EXPECT_EQ(reader.operation->target().value, 70U);
}

// One catch-up per backoff. After its catch-up, a retry meets a competitor that started meanwhile with a higher
// rank and is still in progress. That is a real duel, so the attempt aborts to back off again, not to catch up twice.
TEST(ActiveDiskPaxosProtocol, ACatchUpComesOncePerBackoff) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client busy(2, 3);
  Client retry(1, 3);
  busy.operation.emplace(true, Value{1}, busy.wid, busy.known, busy.floors);
  run_until_write_phase(cluster, busy, stale);
  retry.operation.emplace(true, Value{70}, retry.wid, retry.known, retry.floors);
  open_round(retry);
  deliver_all_and_close(cluster, retry, stale);
  ASSERT_EQ(retry.operation->phase(), Operation<Value>::Phase::ABORTED);

  // While the retry backs off, `busy` finishes, runs three more writes and starts a fourth.
  deliver_all_and_close(cluster, busy, stale);
  for (Value value = 2; value <= 4; ++value) {
    busy.operation.emplace(true, value, busy.wid, busy.known, busy.floors);
    run_alone(cluster, busy);
  }
  busy.operation.emplace(true, Value{5}, busy.wid, busy.known, busy.floors);
  run_until_write_phase(cluster, busy, stale);

  // After the backoff the retry is doomed by that operation in progress, and catches up.
  retry.operation->begin_attempt();
  open_round(retry);
  deliver_all_and_close(cluster, retry, stale);
  ASSERT_EQ(retry.operation->phase(), Operation<Value>::Phase::RANKED_READ);
  ASSERT_EQ(retry.operation->catch_ups(), 1U);

  // Another client takes a rank above the caught-up one, and its rr-read lands before the retry's next round.
  Client rival(3, 3);
  rival.floors.rank_counter = Tag{retry.operation->rank()}.seq() + 1;
  rival.operation.emplace(true, Value{80}, rival.wid, rival.known, rival.floors);
  run_until_write_phase(cluster, rival, stale);
  deliver_all_and_close(cluster, retry, stale);
  EXPECT_EQ(retry.operation->phase(), Operation<Value>::Phase::ABORTED) << "a second catch-up without a backoff";
  EXPECT_EQ(retry.operation->catch_ups(), 1U);
}

// The landing prediction. Each round closes on a majority, and the slow replica's swap lands after that, unread. The
// next operation needs that replica in its majority. Its seed must be the slot the unread swap installed, or its
// compare misses and costs a round. With the prediction, every operation takes the minimum, two rounds.
TEST(ActiveDiskPaxosProtocol, LandingPredictionKeepsTwoRoundsWithASlowReplica) {
  Cluster cluster(3);
  Client client(1, 3);
  for (std::size_t operation = 0; operation < 6; ++operation) {
    const bool write = operation % 2 == 0;
    client.operation.emplace(write, static_cast<Value>(operation + 1), client.wid, client.known, client.floors);
    EXPECT_EQ(run_with_slow_replica(cluster, client, operation % 3), 2U) << "operation " << operation;
    ASSERT_EQ(client.operation->phase(), Operation<Value>::Phase::COMMITTED);
    EXPECT_EQ(client.operation->attempts(), 1U);
  }
  for (std::size_t replica = 0; replica < cluster.slots.size(); ++replica) {
    EXPECT_TRUE(active_disk_paxos::same_bytes(client.known[replica], cluster.slots[replica]))
        << "the predicted seed of replica " << replica << " is not its slot";
  }
}

// A write's tag is above the handle's own last tag, even when no replica shows that tag.
TEST(ActiveDiskPaxosProtocol, AWriteTagIsAboveTheHandlesLastOne) {
  Cluster cluster(3);
  Client client(1, 3);
  client.floors.tag_seq = 50;
  client.operation.emplace(true, Value{3}, client.wid, client.known, client.floors);
  run_alone(cluster, client);
  EXPECT_EQ(Tag{client.operation->write_tag()}.seq(), 51U);
  EXPECT_EQ(client.floors.tag_seq, 51U);
  for (const Word &slot : cluster.slots) {
    EXPECT_EQ(slot.value_tag, client.operation->write_tag());
  }
}

// --- randomized concurrent histories and the linearizability check ---
// Every write carries a unique tag and a unique value. The tag order is the witness: ordering the writes by tag, and
// each read right after the write whose tag it returned, must give a linearization. The checks below are what makes
// that witness valid.
// - Every write tag is unique and every read returns a written tag (or 0) with that write's value.
// - A read never returns a tag whose write started after the read ended.
// - When A completes before B starts: tag(A) < tag(B) if B is a write, tag(A) <= tag(B) if B is a read.
namespace {

constexpr std::size_t NEVER = std::numeric_limits<std::size_t>::max();

struct HistoryEntry {
  std::size_t start{0};
  std::size_t end{NEVER};  ///< NEVER: still in flight when the schedule ended
  bool is_write{false};
  std::uint64_t tag{0};  ///< a write's own tag, or the tag a read returned
  Value value{0};
};

using Writes = std::map<std::uint64_t, const HistoryEntry *>;

/** The writes of `history` by tag; a write without a unique tag is a violation. */
std::string_view index_writes(const std::vector<HistoryEntry> &history, Writes &writes) {
  for (const HistoryEntry &entry : history) {
    if (!entry.is_write) {
      continue;
    }
    if (entry.tag == 0 || writes.contains(entry.tag)) {
      return "a write without a unique tag";
    }
    writes[entry.tag] = &entry;
  }
  return {};
}

/** Whether one read returned a write that exists, with its value, and that started before the read ended. */
std::string_view check_read(const HistoryEntry &read, const Writes &writes) {
  if (read.tag == 0) {
    return read.value == 0 ? std::string_view{} : "a read returned a value under the initial tag";
  }
  const auto found = writes.find(read.tag);
  if (found == writes.end()) {
    return "a read returned a tag nobody wrote";
  }
  if (found->second->value != read.value) {
    return "a read returned a value its tag does not name";
  }
  if (found->second->start >= read.end) {
    return "a read returned a write that started after it ended";
  }
  return {};
}

/** Whether every pair of operations that do not overlap is ordered by tag the way real time orders it. */
std::string_view check_real_time(const std::vector<HistoryEntry> &history) {
  for (const HistoryEntry &earlier : history) {
    for (const HistoryEntry &later : history) {
      const bool before = earlier.end != NEVER && earlier.end < later.start;
      if (before && (later.is_write ? earlier.tag >= later.tag : earlier.tag > later.tag)) {
        return "real-time order broken: an operation that started later is ordered first";
      }
    }
  }
  return {};
}

/** The first violation found, or the empty view. */
std::string_view linearizability_violation(const std::vector<HistoryEntry> &history) {
  Writes writes;
  if (const std::string_view violation = index_writes(history, writes); !violation.empty()) {
    return violation;
  }
  for (const HistoryEntry &entry : history) {
    if (entry.is_write) {
      continue;
    }
    if (const std::string_view violation = check_read(entry, writes); !violation.empty()) {
      return violation;
    }
  }
  return check_real_time(history);
}

}  // namespace

TEST(ActiveDiskPaxosProtocol, TheCheckerCatchesANewOldInversion) {
  // A write of tag 5, then a read of it, then a read of the initial value: not linearizable.
  const std::vector<HistoryEntry> history{
      {.start = 1, .end = 2, .is_write = true, .tag = 5, .value = 7},
      {.start = 3, .end = 4, .is_write = false, .tag = 5, .value = 7},
      {.start = 5, .end = 6, .is_write = false, .tag = 0, .value = 0},
  };
  EXPECT_FALSE(linearizability_violation(history).empty());
}

namespace {

/** One randomized schedule over `replicas` replicas and `clients` clients; the violation found, or empty. */
// One random schedule is explored in one body, as in abd_test.cpp.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::string_view run_random_schedule(unsigned seed, std::size_t replicas, std::size_t clients, std::size_t &completed) {
  std::mt19937 generator(seed);
  Cluster cluster(replicas);
  std::vector<Client> runners;
  runners.reserve(clients);
  for (std::size_t index = 0; index < clients; ++index) {
    runners.emplace_back(static_cast<std::uint16_t>(index + 1), replicas);
  }

  std::vector<HistoryEntry> history;
  std::vector<std::optional<HistoryEntry>> pending(clients);
  std::vector<Request<Value>> stale;
  std::size_t clock = 0;
  Value next_value = 1;
  std::uniform_int_distribution<std::size_t> pick_client(0, clients - 1);
  std::uniform_int_distribution<int> coin(0, 1);
  std::uniform_int_distribution<int> percent(0, 99);
  std::uniform_int_distribution<std::size_t> backoff_turns(0, 6);

  for (int step = 0; step < 2500; ++step) {
    // A stale request of a closed round may land at any time; it answers nobody.
    if (!stale.empty() && percent(generator) < 15) {
      std::uniform_int_distribution<std::size_t> pick(0, stale.size() - 1);
      const std::size_t which = pick(generator);
      const Request<Value> late = stale[which];
      stale.erase(stale.begin() + static_cast<long>(which));
      if (percent(generator) < 50) {  // half of them are dropped instead (the replica saw a newer request first)
        (void) cluster.cas(late.replica, late.expected, late.desired);
      }
      continue;
    }

    const std::size_t index = pick_client(generator);
    Client &client = runners[index];
    if (!client.operation.has_value() || client.operation->phase() == Operation<Value>::Phase::COMMITTED) {
      if (client.operation.has_value()) {
        HistoryEntry entry = *pending[index];
        entry.end = ++clock;
        entry.tag = client.operation->is_write() ? client.operation->write_tag() : client.operation->target().tag;
        if (!client.operation->is_write()) {
          entry.value = client.operation->target().value;
        }
        history.push_back(entry);
        ++completed;
      }
      const bool write = coin(generator) == 1;
      const bool fast = coin(generator) == 1;  // half of the reads try the survey first
      const Value value = write ? next_value++ : 0;
      client.operation.emplace(write, value, client.wid, client.known, client.floors, fast);
      pending[index] = HistoryEntry{.start = ++clock, .is_write = write, .value = value};
      open_round(client);
      continue;
    }

    if (client.operation->phase() == Operation<Value>::Phase::ABORTED) {
      if (--client.backing_off == 0) {
        client.operation->begin_attempt();
        open_round(client);
      }
      continue;
    }

    // Deliver one request of the open round, picked at random; close the round once the majority lacks nothing.
    std::uniform_int_distribution<std::size_t> pick(0, client.round.size() - 1);
    const std::size_t which = pick(generator);
    const Request<Value> request = client.round[which];
    client.round.erase(client.round.begin() + static_cast<long>(which));
    deliver(cluster, client, request);
    if (client.answers.size() >= client.operation->needed()) {
      close_round(client, stale, backoff_turns(generator));
    }
  }

  // A write still in flight may have installed its tag: record it, completing nothing.
  for (std::size_t index = 0; index < clients; ++index) {
    const Client &client = runners[index];
    if (!pending[index] || !client.operation.has_value() || !client.operation->is_write()) {
      continue;
    }
    if (client.operation->phase() == Operation<Value>::Phase::COMMITTED) {
      HistoryEntry entry = *pending[index];
      entry.end = ++clock;
      entry.tag = client.operation->write_tag();
      history.push_back(entry);
      ++completed;
    } else if (client.operation->write_tag() != 0) {
      HistoryEntry entry = *pending[index];
      entry.tag = client.operation->write_tag();
      history.push_back(entry);
    }
  }

  if (cluster.tag_value_conflict) {
    return "one tag named two values";
  }
  if (cluster.rank_went_down) {
    return "a swap lowered a rank";
  }
  return linearizability_violation(history);
}

}  // namespace

TEST(ActiveDiskPaxosProtocol, RandomizedSchedulesLinearize) {
  for (const std::size_t replicas : {std::size_t{1}, std::size_t{3}, std::size_t{5}}) {
    for (unsigned seed = 0; seed < 150; ++seed) {
      std::size_t completed = 0;
      const std::string_view violation = run_random_schedule(seed, replicas, 4, completed);
      ASSERT_TRUE(violation.empty()) << "replicas " << replicas << " seed " << seed << ": " << violation;
      // A smoke check of liveness, not a bound. Over 5 000 seeds with these 4 clients, the fewest completions were
      // 17, at 5 replicas; with 6 clients they fall to 4.
      ASSERT_GE(completed, 10U) << "replicas " << replicas << " seed " << seed << ": the schedule made no progress";
    }
  }
}

// --- the driver against the real primitives ---
//
// The register handle runs over the real registers::Register and registers::Batch, on the single-node cluster. There
// n = 1, the quorum is this node, and every primitive is served from its own slot without a wire. The tests skip
// where binding a socket to a device needs root.

TEST(ActiveDiskPaxosDriver, SingleNodeReadsBackItsWrites) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  active_disk_paxos::AtomicRegister<std::uint64_t> handle(instance, "adp");
  EXPECT_EQ(handle.replicas(), 1U);
  EXPECT_EQ(handle.read(), 0U);
  handle.write(7);
  EXPECT_EQ(handle.read(), 7U);
  handle.write(9);
  EXPECT_EQ(handle.read(), 9U);

  const auto &statistics = handle.statistics();
  EXPECT_EQ(statistics.operations, 5U);
  EXPECT_EQ(statistics.reads, 3U);
  EXPECT_EQ(statistics.aborts, 0U);
  EXPECT_EQ(statistics.attempts, 5U);
  EXPECT_EQ(statistics.rounds, 10U);  // alone, every operation is one rr-read round and one rr-write round

  // The asynchronous form completes inline on a single node, and its callback may start the next operation.
  std::optional<std::uint64_t> seen;
  handle.write_async(11, [&handle, &seen](const std::uint64_t &) {
    handle.read_async([&seen](const std::uint64_t &value) { seen = value; });
  });
  while (!seen.has_value()) {
    (void) instance.step(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(*seen, 11U);

  // A second register is independent.
  active_disk_paxos::AtomicRegister<std::uint64_t> other(instance, "adp2");
  EXPECT_EQ(other.read(), 0U);
  EXPECT_EQ(handle.read(), 11U);
}

TEST(ActiveDiskPaxosDriver, AFastReadEndsOnItsSurveyWhenTheMajorityAgrees) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  active_disk_paxos::AtomicRegister<std::uint64_t> handle(instance, "adp-fast", true);
  handle.write(5);
  EXPECT_EQ(handle.read(), 5U);
  EXPECT_EQ(handle.read(), 5U);
  const auto &statistics = handle.statistics();
  EXPECT_EQ(statistics.fast_reads, 2U);  // one replica always agrees with itself
  EXPECT_EQ(statistics.rounds, 4U);      // the write's two rounds, then one survey per read
  EXPECT_EQ(statistics.attempts, 1U);    // only the write ran a ranked attempt
}

TEST(ActiveDiskPaxosProtocol, ASurveyThatDisagreesFallsBackToTheRankedRead) {
  Cluster cluster(3);
  std::vector<Request<Value>> stale;
  Client writer(1, 3);
  writer.operation.emplace(true, Value{8}, writer.wid, writer.known, writer.floors);
  run_until_write_phase(cluster, writer, stale);
  deliver_only(cluster, writer, 0);  // the write lands at replica 0 alone: no majority agrees on a write rank

  Client reader(2, 3);
  reader.operation.emplace(false, Value{}, reader.wid, reader.known, reader.floors, true);
  ASSERT_EQ(reader.operation->phase(), Operation<Value>::Phase::SURVEY);
  open_round(reader);
  deliver_only(cluster, reader, 0);
  deliver_only(cluster, reader, 1);
  close_round(reader, stale, 0);
  ASSERT_EQ(reader.operation->phase(), Operation<Value>::Phase::RANKED_READ) << "the survey disagreed";

  run_alone(cluster, reader);
  EXPECT_FALSE(reader.operation->fast());
  EXPECT_EQ(reader.operation->target().value, 8U);  // the write-back adopts the highest write rank
}
