// Protocol tests for Disk Paxos in examples/protocols/disk_paxos_core.h. The rules of the paper's Fig. 1 and the
// APPLY of the register are exercised directly. The protocol is exercised through the real `Operation` state machine,
// the one the register handle drives, against simulated disks that serve the primitive read and write. A disk drops a
// write of a client whose op id is below the last write of that client it executed, as the engine's reply cache does.
// Hand-built schedules cover a lone operation, a higher ballot aborting a lower one, and the own block among the
// blocks seen. Randomized schedules follow, with writes that land after their round closed, validated by a
// linearizability check over the tags. The tests at the bottom drive the real DiskPaxosRegister on the single-node
// cluster, which needs no wire. It runs alone on its key, then against another client's block with a higher ballot.
#include "disk_paxos_core.h"
#include "privilege.h"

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

using commpass::registers::Tag;
using disk_paxos::Block;
using disk_paxos::Floors;
using disk_paxos::Operation;
using disk_paxos::Request;
using disk_paxos::State;

namespace rules = disk_paxos::rules;

namespace {

using Value = std::uint32_t;
using Word = Block<Value>;
using Phase = Operation<Value>::Phase;

/** A ballot of writer `wid` with counter `counter`, as raw bits. */
std::uint64_t ballot_of(std::uint64_t counter, std::uint16_t wid) {
  return Tag::make(counter, wid).raw;
}

}  // namespace

// --- the rules ---

TEST(DiskPaxosRules, AHigherBallotAborts) {
  const std::uint64_t mine = ballot_of(5, 1);
  EXPECT_TRUE(rules::aborts(Word{ballot_of(6, 0), 0, 0, 0}, mine));
  EXPECT_FALSE(rules::aborts(Word{ballot_of(4, 2), ballot_of(4, 2), 0, 0}, mine));
  EXPECT_FALSE(rules::aborts(Word{mine, 0, 0, 0}, mine)) << "an equal ballot is the reader's own number";
}

TEST(DiskPaxosRules, ApplyIsIdempotentForWritesAndNeutralForReads) {
  const State<Value> first = rules::apply(State<Value>{}, true, 10, Value{1});
  EXPECT_EQ(first.tag, 10U);
  EXPECT_EQ(rules::apply(first, true, 10, Value{1}).tag, 10U);
  const State<Value> newer = rules::apply(first, true, 20, Value{2});
  EXPECT_EQ(rules::apply(newer, true, 10, Value{1}).value, 2U);
  EXPECT_EQ(rules::apply(newer, false, 0, Value{9}).value, 2U);
}

TEST(DiskPaxosRules, QuorumIsTheMajority) {
  EXPECT_EQ(rules::quorum(1), 1U);
  EXPECT_EQ(rules::quorum(3), 2U);
  EXPECT_EQ(rules::quorum(5), 3U);
}

// --- the state machine over simulated disks ---

namespace {

/**
 * Disks that hold one block per client and serve read and write. A write carries the op id of its client. A disk drops
 * a write whose op id is below the last write of that client it executed, as the engine's reply cache does. Every
 * install is watched for the invariant the tags rest on: one tag names one value.
 */
struct Disks {
  Disks(std::size_t disks, std::size_t clients)
      : blocks(disks, std::vector<Word>(clients)), last_write(disks, std::vector<std::uint64_t>(clients, 0)) {}

  std::vector<std::vector<Word>> blocks;               ///< [disk][client]
  std::vector<std::vector<std::uint64_t>> last_write;  ///< [disk][client]: the op id of the last write executed
  std::map<std::uint64_t, Value> tag_values;
  bool tag_value_conflict{false};

  /** A write of `client` with op id `op_id`; whether the disk executed it. */
  bool write(std::size_t disk, std::size_t client, const Word &block, std::uint64_t op_id) {
    if (op_id < last_write[disk][client]) {
      return false;
    }
    last_write[disk][client] = op_id;
    blocks[disk][client] = block;
    if (block.bal != 0) {
      const auto [position, fresh] = tag_values.try_emplace(block.value_tag, block.value);
      if (!fresh && position->second != block.value) {
        tag_value_conflict = true;
      }
    }
    return true;
  }
};

/** A request in flight, with the op id its client gave it. */
struct Sent {
  Request<Value> request;
  std::uint64_t op_id{0};
};

/** One client of the simulation: its index, its block for the key, its numbers, and the operation it runs. */
struct Client {
  Client(std::size_t client_index, std::uint16_t client_wid) : index(client_index), wid(client_wid) {}

  std::size_t index;
  std::uint16_t wid;
  Word own{};
  Floors floors;
  std::uint64_t next_op_id{1};
  std::optional<Operation<Value>> operation;
  std::vector<Sent> round;     ///< requests of the open round not delivered yet
  std::size_t answered{0};     ///< answers of the open round
  std::size_t backing_off{0};  ///< scheduling turns left before the next ballot
};

/** Open the next round of `client`: its requests go in flight, each with an op id. */
void open_round(Client &client) {
  client.round.clear();
  client.answered = 0;
  for (const Request<Value> &request : client.operation->round()) {
    client.round.push_back(Sent{request, client.next_op_id++});
  }
}

/** Deliver one request of `client`'s open round and feed its answer, if any, to the operation. */
void deliver(Disks &disks, Client &client, const Sent &sent) {
  if (sent.request.is_write) {
    if (disks.write(sent.request.disk, sent.request.client, sent.request.block, sent.op_id)) {
      client.operation->acknowledged(sent.request.disk);
      ++client.answered;
    }
    return;
  }
  client.operation->seen(disks.blocks[sent.request.disk][sent.request.client]);
  ++client.answered;
}

/** Close the round once it has its answers: what was not delivered stays in flight; the next round opens. */
void close_round(Client &client, std::vector<Sent> &stale, std::size_t backoff_turns) {
  stale.insert(stale.end(), client.round.begin(), client.round.end());
  client.round.clear();
  client.operation->end_round();
  if (client.operation->phase() == Phase::ABORTED) {
    client.backing_off = backoff_turns + 1;
  } else if (client.operation->phase() != Phase::COMMITTED) {
    open_round(client);
  }
}

/** Whether the open round has the answers it needs. */
bool round_complete(const Client &client) {
  return client.answered >= client.operation->needed();
}

/** Run `client`'s operation to its end, every request delivered in order; the rounds it took. */
std::size_t run_alone(Disks &disks, Client &client) {
  std::vector<Sent> stale;
  std::size_t rounds = 0;
  open_round(client);
  while (client.operation->phase() != Phase::COMMITTED) {
    if (client.operation->phase() == Phase::ABORTED) {
      client.operation->begin_attempt();
      open_round(client);
    }
    const std::vector<Sent> round = client.round;
    for (const Sent &sent : round) {
      deliver(disks, client, sent);
    }
    client.round.clear();
    close_round(client, stale, 0);
    ++rounds;
  }
  return rounds;
}

/** Deliver the requests of the open round that go to `disk_set` alone, then close the round. */
void run_round_on(Disks &disks, Client &client, const std::vector<std::size_t> &disk_set, std::vector<Sent> &stale) {
  std::vector<Sent> kept;
  for (const Sent &sent : client.round) {
    if (std::ranges::find(disk_set, sent.request.disk) != disk_set.end()) {
      deliver(disks, client, sent);
    } else {
      kept.push_back(sent);
    }
  }
  client.round = std::move(kept);
  close_round(client, stale, 0);
}

}  // namespace

TEST(DiskPaxosProtocol, AloneAnOperationTakesFourRoundsAndAReadReturnsTheWrite) {
  Disks disks(3, 2);
  Client writer(0, 1);
  writer.operation.emplace(true, Value{42}, writer.wid, writer.index, 2, 3, writer.own, writer.floors);
  EXPECT_EQ(run_alone(disks, writer), 4U) << "two phases, each a write round and a read round";
  EXPECT_EQ(writer.operation->attempts(), 1U);
  for (const auto &disk : disks.blocks) {
    EXPECT_EQ(disk[0].value, 42U);
    EXPECT_EQ(disk[0].bal, writer.operation->ballot());
  }

  Client reader(1, 2);
  reader.operation.emplace(false, Value{}, reader.wid, reader.index, 2, 3, reader.own, reader.floors);
  run_alone(disks, reader);
  EXPECT_EQ(reader.operation->target().value, 42U);
  EXPECT_EQ(reader.operation->target().tag, writer.operation->write_tag());
}

TEST(DiskPaxosProtocol, AHigherBallotAbortsALowerOne) {
  Disks disks(3, 2);
  std::vector<Sent> stale;
  Client low(0, 1);
  Client high(1, 2);
  high.floors.rank_counter = 10;  // high's ballots start above low's

  // low finishes its first phase and is about to start its second.
  low.operation.emplace(true, Value{1}, low.wid, low.index, 2, 3, low.own, low.floors);
  open_round(low);
  run_round_on(disks, low, {0, 1, 2}, stale);  // the first write round
  run_round_on(disks, low, {0, 1, 2}, stale);  // the first read round
  ASSERT_EQ(low.operation->phase(), Phase::TWO_WRITE);

  // high writes its higher ballot to every disk in its first phase.
  high.operation.emplace(false, Value{}, high.wid, high.index, 2, 3, high.own, high.floors);
  open_round(high);
  run_round_on(disks, high, {0, 1, 2}, stale);
  ASSERT_EQ(high.operation->phase(), Phase::ONE_READ);

  // The second phase of low reads the block of high and must abort.
  run_round_on(disks, low, {0, 1, 2}, stale);  // the second write round
  run_round_on(disks, low, {0, 1, 2}, stale);  // the second read round
  EXPECT_EQ(low.operation->phase(), Phase::ABORTED);
}

// The paper's blocksSeen starts with the own block of the client. Here the own block of the reader is the only one
// that carries the committed value. Its write committed on disks 0 and 1. Its next read reads the blocks of the other
// client from disks 1 and 2, which never held anything. Leaving the own block out would return the initial value.
TEST(DiskPaxosProtocol, TheOwnBlockIsAmongTheBlocksSeen) {
  Disks disks(3, 2);
  std::vector<Sent> stale;
  Client client(0, 1);
  client.operation.emplace(true, Value{7}, client.wid, client.index, 2, 3, client.own, client.floors);
  open_round(client);
  for (int round = 0; round < 4; ++round) {
    run_round_on(disks, client, {0, 1}, stale);
  }
  ASSERT_EQ(client.operation->phase(), Phase::COMMITTED);

  client.operation.emplace(false, Value{}, client.wid, client.index, 2, 3, client.own, client.floors);
  open_round(client);
  for (int round = 0; round < 4; ++round) {
    run_round_on(disks, client, {1, 2}, stale);
  }
  ASSERT_EQ(client.operation->phase(), Phase::COMMITTED);
  EXPECT_EQ(client.operation->target().value, 7U);
}

// --- randomized concurrent histories and the linearizability check ---
// The tag order is the witness, as in active_disk_paxos_test.cpp. The writes go in tag order, each read right after
// the write whose tag it returned. The checks below are what makes that witness valid.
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

/** Record the end of `client`'s committed operation in `history`. */
void record_end(std::vector<HistoryEntry> &history, const HistoryEntry &pending, const Client &client,
                std::size_t end) {
  HistoryEntry entry = pending;
  entry.end = end;
  entry.tag = client.operation->is_write() ? client.operation->write_tag() : client.operation->target().tag;
  if (!client.operation->is_write()) {
    entry.value = client.operation->target().value;
  }
  history.push_back(entry);
}

/** One randomized schedule over `disk_count` disks and `clients` clients; the violation found, or empty. */
// One random schedule is explored in one body, as in active_disk_paxos_test.cpp.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
std::string_view run_random_schedule(unsigned seed, std::size_t disk_count, std::size_t clients,
                                     std::size_t &completed) {
  std::mt19937 generator(seed);
  Disks disks(disk_count, clients);
  std::vector<Client> runners;
  runners.reserve(clients);
  for (std::size_t index = 0; index < clients; ++index) {
    runners.emplace_back(index, static_cast<std::uint16_t>(index + 1));
  }

  std::vector<HistoryEntry> history;
  std::vector<std::optional<HistoryEntry>> pending(clients);
  std::vector<Sent> stale;
  std::size_t clock = 0;
  Value next_value = 1;
  std::uniform_int_distribution<std::size_t> pick_client(0, clients - 1);
  std::uniform_int_distribution<int> coin(0, 1);
  std::uniform_int_distribution<int> percent(0, 99);
  std::uniform_int_distribution<std::size_t> backoff_turns(0, 6);

  // More disks and clients mean more requests and more aborts per operation: the steps grow with them.
  const std::size_t steps = 2000 * disk_count * clients;
  for (std::size_t step = 0; step < steps; ++step) {
    // A write of a closed round may land at any time, or never; a disk drops it below its client's last write.
    if (!stale.empty() && percent(generator) < 15) {
      std::uniform_int_distribution<std::size_t> pick(0, stale.size() - 1);
      const std::size_t which = pick(generator);
      const Sent late = stale[which];
      stale.erase(stale.begin() + static_cast<long>(which));
      if (late.request.is_write && percent(generator) < 50) {
        (void) disks.write(late.request.disk, late.request.client, late.request.block, late.op_id);
      }
      continue;
    }

    const std::size_t index = pick_client(generator);
    Client &client = runners[index];
    if (!client.operation.has_value() || client.operation->phase() == Phase::COMMITTED) {
      const bool write = coin(generator) == 1;
      const Value value = write ? next_value++ : 0;
      client.operation.emplace(write, value, client.wid, client.index, clients, disk_count, client.own, client.floors);
      pending[index] = HistoryEntry{.start = ++clock, .is_write = write, .value = value};
      open_round(client);
      continue;
    }

    if (client.operation->phase() == Phase::ABORTED) {
      if (--client.backing_off == 0) {
        client.operation->begin_attempt();
        open_round(client);
      }
      continue;
    }

    // Deliver one request of the open round, picked at random; close the round once it has its answers.
    if (!client.round.empty()) {
      std::uniform_int_distribution<std::size_t> pick(0, client.round.size() - 1);
      const std::size_t which = pick(generator);
      const Sent sent = client.round[which];
      client.round.erase(client.round.begin() + static_cast<long>(which));
      deliver(disks, client, sent);
    }
    if (round_complete(client)) {
      close_round(client, stale, backoff_turns(generator));
    }
    // The operation ends at its commit: an operation that starts after it is not concurrent with it.
    if (client.operation->phase() == Phase::COMMITTED && pending[index].has_value()) {
      record_end(history, *pending[index], client, ++clock);
      pending[index].reset();
      ++completed;
    }
  }

  // A write still in flight may have installed its tag: record it, completing nothing.
  for (std::size_t index = 0; index < clients; ++index) {
    const Client &client = runners[index];
    if (!pending[index] || !client.operation.has_value() || !client.operation->is_write()) {
      continue;
    }
    if (client.operation->write_tag() != 0) {
      HistoryEntry entry = *pending[index];
      entry.tag = client.operation->write_tag();
      history.push_back(entry);
    }
  }

  if (disks.tag_value_conflict) {
    return "one tag named two values";
  }
  return linearizability_violation(history);
}

}  // namespace

TEST(DiskPaxosProtocol, TheCheckerCatchesANewOldInversion) {
  const std::vector<HistoryEntry> history{
      {.start = 1, .end = 2, .is_write = true, .tag = 5, .value = 7},
      {.start = 3, .end = 4, .is_write = false, .tag = 5, .value = 7},
      {.start = 5, .end = 6, .is_write = false, .tag = 0, .value = 0},
  };
  EXPECT_FALSE(linearizability_violation(history).empty());
}

TEST(DiskPaxosProtocol, RandomizedSchedulesLinearize) {
  for (const std::size_t disk_count : {std::size_t{1}, std::size_t{3}, std::size_t{5}}) {
    for (const std::size_t clients : {std::size_t{2}, std::size_t{3}}) {
      for (unsigned seed = 0; seed < 100; ++seed) {
        std::size_t completed = 0;
        const std::string_view violation = run_random_schedule(seed, disk_count, clients, completed);
        ASSERT_TRUE(violation.empty()) << "disks " << disk_count << " clients " << clients << " seed " << seed << ": "
                                       << violation;
        // A smoke check of liveness, not a bound: the fewest seen in a schedule is above 100.
        ASSERT_GE(completed, 50U) << "disks " << disk_count << " clients " << clients << " seed " << seed
                                  << ": the schedule made no progress";
      }
    }
  }
}

// --- the driver against the real primitives ---
//
// The register handle runs over the real registers::Register and registers::Batch on the single-node cluster. There
// every round is served from the node's own slot. The tests skip where binding a socket to a device needs root.

TEST(DiskPaxosDriver, SingleNodeReadsBackItsWrites) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  disk_paxos::DiskPaxosRegister<std::uint64_t> handle(instance, {"dp/0"}, 0);
  EXPECT_EQ(handle.disks(), 1U);
  EXPECT_EQ(handle.read(), 0U);
  handle.write(7);
  EXPECT_EQ(handle.read(), 7U);
  handle.write(9);
  EXPECT_EQ(handle.read(), 9U);

  const auto &statistics = handle.statistics();
  EXPECT_EQ(statistics.operations, 5U);
  EXPECT_EQ(statistics.reads, 3U);
  EXPECT_EQ(statistics.aborts, 0U);
  EXPECT_EQ(statistics.rounds, 10U);  // alone, an operation's two read rounds have no other block to read

  // The asynchronous form completes inline on a single node, and its callback may start the next operation.
  std::optional<std::uint64_t> seen;
  handle.write_async(11, [&handle, &seen](const std::uint64_t &) {
    handle.read_async([&seen](const std::uint64_t &value) { seen = value; });
  });
  while (!seen.has_value()) {
    (void) instance.step(std::chrono::milliseconds(1));
  }
  EXPECT_EQ(*seen, 11U);
}

// The key has three blocks and the handle plays the middle client, so its read rounds open two batches, which the node
// serves inline. The block of client 0, written beforehand through its register, holds a committed write under a
// higher ballot. The first ballot of the handle aborts on it and backs off; the retry starts above it and reads it.
TEST(DiskPaxosDriver, AnotherClientsHigherBallotAbortsThenItsWriteIsRead) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  disk_paxos::DiskPaxosRegister<std::uint64_t> handle(instance, {"dp/k/0", "dp/k/1", "dp/k/2"}, 1);
  const auto other = static_cast<std::uint16_t>(handle.block_register(0).wid() + 1);
  const std::uint64_t ballot = ballot_of(3, other);
  const Block<std::uint64_t> committed{.mbal = ballot, .bal = ballot, .value_tag = ballot_of(1, other), .value = 42};
  handle.block_register(0).write(0, committed);

  EXPECT_EQ(handle.read(), 42U);
  const auto &statistics = handle.statistics();
  EXPECT_EQ(statistics.aborts, 1U);
  EXPECT_EQ(statistics.attempts, 2U);
  EXPECT_EQ(statistics.rounds, 6U) << "the aborted ballot's two rounds, then the four of the retry";

  handle.write(7);
  EXPECT_EQ(handle.read(), 7U);
  EXPECT_EQ(statistics.aborts, 1U) << "the next ballots start above the ballot the handle saw";
  EXPECT_EQ(handle.block_register(0).read(0).mbal, ballot) << "a client writes its own block only";
}

// The engine allows one batch per register per node. A batch held open on the block of client 2 makes the read round
// of the handle refused: the operation throws, and the handle is free again. Once the batch ends, the next operations
// run as usual.
TEST(DiskPaxosDriver, ARefusedBatchEndsTheOperationAndFreesTheHandle) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  disk_paxos::DiskPaxosRegister<std::uint64_t> handle(instance, {"dp/r/0", "dp/r/1", "dp/r/2"}, 1);
  {
    const auto held = handle.block_register(2).batch();
    EXPECT_ANY_THROW((void) handle.read());
    EXPECT_FALSE(handle.busy());
  }
  const auto &statistics = handle.statistics();
  EXPECT_EQ(statistics.attempts, 1U) << "the abandoned operation's ballot is counted";
  EXPECT_EQ(statistics.rounds, 1U) << "its write round was sent; its refused read round was not";

  handle.write(5);
  EXPECT_EQ(handle.read(), 5U);
}
