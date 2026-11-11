// Protocol tests for the ABD client in examples/protocols/abd_core.h. The word layout and the two decision rules
// are exercised directly. The protocol is exercised through a step-driven mirror of the driver, running against
// five in-memory replica slots with the primitive-CAS semantic, with no network and no Commpass instance. It runs
// first on hand-built schedules: the write-back that prevents new-old inversion, the wid tiebreak under concurrent
// writers, and the aborted write. It then runs on randomized ones, validated by a register-specific linearizability
// check. The tests at the bottom drive the real AtomicRegister over the real registers::Register, on the
// single-node cluster that needs no wire. Like every Commpass::init test here, they skip where binding a socket to a
// device needs root.
#include "abd_core.h"
#include "privilege.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

using abd::CasWord;
using commpass::registers::Tag;

// --- the word layout ---

TEST(AbdCasWord, PackUnpackRoundTrip) {
  const CasWord word = CasWord::make(0x0abc'def0'123ULL, 0xa, 0x55aa);
  EXPECT_EQ(word.seq(), 0x0abc'def0'123ULL);
  EXPECT_EQ(word.wid(), 0xa);
  EXPECT_EQ(word.value(), 0x55aa);

  // The widest wid the 5-bit field holds: 31, the wid of the last member of a 32-member cluster.
  const CasWord top = CasWord::make(1, 31, 0xffff);
  EXPECT_EQ(top.seq(), 1U);
  EXPECT_EQ(top.wid(), 31U);
  EXPECT_EQ(top.value(), 0xffffU);

  // The corners of every field at once: the largest seq the 43-bit field holds, beside the largest wid and the
  // largest value.
  static constexpr std::uint64_t MAX_SEQ = (std::uint64_t{1} << CasWord::SEQ_BITS) - 1;
  const CasWord full = CasWord::make(MAX_SEQ, 31, 0xffff);
  EXPECT_EQ(full.seq(), MAX_SEQ);
  EXPECT_EQ(full.wid(), 31U);
  EXPECT_EQ(full.value(), 0xffffU);
  EXPECT_EQ(full.raw, ~std::uint64_t{0});  // the three fields fill the word
}

TEST(AbdCasWord, TagBitsOrderIgnoresValue) {
  // Same (seq, wid), different value: identical tag_bits.
  EXPECT_EQ(CasWord::make(7, 1, 0).tag_bits(), CasWord::make(7, 1, 0xffff).tag_bits());
  // seq dominates, wid tiebreaks, value never influences the order.
  EXPECT_LT(CasWord::make(7, 2, 0xffff).tag_bits(), CasWord::make(8, 0, 0).tag_bits());
  EXPECT_LT(CasWord::make(8, 0, 0xffff).tag_bits(), CasWord::make(8, 1, 0).tag_bits());
  // The tiebreak still spans the whole wid field: the highest wid of a seq sorts under the lowest wid of the next one.
  EXPECT_LT(CasWord::make(7, 31, 0xffff).tag_bits(), CasWord::make(8, 0, 0).tag_bits());
  EXPECT_LT(CasWord::make(8, 30, 0xffff).tag_bits(), CasWord::make(8, 31, 0).tag_bits());
}

TEST(AbdCasWord, Limits) {
  EXPECT_EQ(CasWord::MAX_VALUE_BYTES, 2U);
  EXPECT_EQ(CasWord::MAX_MEMBERS, 32U);
  EXPECT_EQ(CasWord::SEQ_BITS, 43U);
  EXPECT_EQ(CasWord::WID_BITS, 5U);
  EXPECT_EQ(CasWord::VALUE_BITS, 16U);
  static_assert(CasWord::SEQ_BITS + CasWord::WID_BITS + CasWord::VALUE_BITS == 64,
                "the three fields must still fill the 8-byte CAS word");
}

// --- the two decision rules ---

TEST(AbdRules, CasDoneOnSwapOrObsolescence) {
  const auto target = abd::CasWord::make(5, 2, 0).tag_bits();
  EXPECT_TRUE(abd::detail::cas_done(true, 0, target));                                         // swapped
  EXPECT_TRUE(abd::detail::cas_done(false, abd::CasWord::make(6, 1, 0).tag_bits(), target));   // newer there
  EXPECT_TRUE(abd::detail::cas_done(false, target, target));                                   // our own earlier CAS
  EXPECT_FALSE(abd::detail::cas_done(false, abd::CasWord::make(4, 9, 0).tag_bits(), target));  // older: retry
  EXPECT_FALSE(abd::detail::fast_read_ok(2, 3));
  EXPECT_TRUE(abd::detail::fast_read_ok(3, 3));
}

// --- the simulated cluster ---

namespace {

constexpr std::size_t REPLICAS = 5;
constexpr std::size_t QUORUM = (REPLICAS / 2) + 1;

/**
 * Five replica slots, each one raw CasWord, with exactly the primitive the library serves: swap only if the slot
 * equals `expected`, and always report the bytes observed before any swap.
 *
 * Duplicate deliveries are deliberately not modelled. The exactly-once layer underneath replays a retransmission
 * from the reply cache of the replica and never executes it again;
 * tests/unit/runtime/register_primitive_test.cpp pins that. So the client-visible schedule is replay-free by
 * construction. A lost reply is modelled, because a batch that returns at its k-th success really does discard the
 * answers still in flight.
 */
struct Sim {
  std::array<std::uint64_t, REPLICAS> slots{};

  /** Every (seq, wid) ever installed, and the one value it named. */
  std::map<std::uint64_t, std::uint16_t> tag_values;

  /** Set once some tag is caught naming a second value. \see note_install */
  bool tag_value_conflict{false};

  std::uint64_t cas(std::size_t rank, std::uint64_t expected, std::uint64_t desired) {
    const std::uint64_t prior = slots[rank];
    if (prior == expected) {
      note_install(desired);
      slots[rank] = desired;
    }
    return prior;
  }

  [[nodiscard]] std::uint64_t read(std::size_t rank) const { return slots[rank]; }

  /**
   * Watches the invariant every tag-ordered register rests on: one (seq, wid) names one value, forever. Break it and
   * the tags stop being a total order on values: two reads could return different bytes for the same tag with no
   * write between them. So every install is checked against it rather than assumed to keep it.
   */
  void note_install(std::uint64_t word) {
    const CasWord installed{word};
    const auto [position, fresh] = tag_values.try_emplace(installed.tag_bits(), installed.value());
    if (!fresh && position->second != installed.value()) {
      tag_value_conflict = true;
    }
  }
};

/**
 * A step-driven mirror of the driver of AtomicRegister. It has the same query: sample while no quorum has answered,
 * take the max, fast-read or fall through. It has the same seeded CAS rounds and the same per-replica exit rule.
 * Both rules are taken from abd_core.h itself (abd::detail::cas_done and fast_read_ok) rather than restated here,
 * so a change to either rule shows up in these schedules. Message delivery is the caller's business, which is what
 * lets a test schedule the interleavings a blocking driver cannot be asked for.
 */
class Client {
 public:
  enum class Phase : std::uint8_t { IDLE, QUERY, INSTALL, DONE };

  explicit Client(std::uint8_t wid) : m_wid(wid) {}

  void start_read() { start(false, 0); }

  void start_write(std::uint16_t value) { start(true, value); }

  /**
   * The deadline fired: the operation returns without a quorum and the handle moves on, carrying whatever it already
   * installed.
   */
  void abandon() { m_phase = Phase::IDLE; }

  /** The query: one replica answers with its current word, and its bit of `m_have` is set. */
  void deliver_read(const Sim &sim, std::size_t rank) {
    if (((m_have >> rank) & 1U) == 0) {
      ++m_have_count;
    }
    m_seeds[rank] = sim.read(rank);
    m_have |= std::uint64_t{1} << rank;
    if (m_have_count >= QUORUM) {
      finish_query();
    }
  }

  /**
   * The install: one replica executes our CAS, seeded with its word when its bit of `m_have` is set. `reply` false
   * is the answer the batch never waited for. The replica still executed, we just never learned what it saw, so the
   * next round re-CASes the rank unchanged.
   */
  void deliver_cas(Sim &sim, std::size_t rank, bool reply = true) {
    const std::uint64_t expected = ((m_have >> rank) & 1U) != 0 ? m_seeds[rank] : std::uint64_t{0};
    const std::uint64_t observed = sim.cas(rank, expected, m_target);
    if (!reply) {
      return;
    }
    if (abd::detail::cas_done(observed == expected, CasWord{observed}.tag_bits(), CasWord{m_target}.tag_bits())) {
      mark_done(rank);
    } else {
      m_seeds[rank] = observed;  // lost to an older tag: adopt what we saw, retry
      if (((m_have >> rank) & 1U) == 0) {
        ++m_have_count;
      }
      m_have |= std::uint64_t{1} << rank;
    }
  }

  [[nodiscard]] Phase phase() const { return m_phase; }

  [[nodiscard]] bool is_write() const { return m_is_write; }

  /** Whether replica `rank` is done: its bit of the `m_done` mask. */
  [[nodiscard]] bool is_done(std::size_t rank) const { return ((m_done >> rank) & 1U) != 0; }

  [[nodiscard]] std::uint64_t target() const { return m_target; }

  /** The tag this operation contributes to the history. */
  [[nodiscard]] std::uint64_t result_tag_bits() const { return CasWord{m_is_write ? m_target : m_max_word}.tag_bits(); }

  [[nodiscard]] std::uint16_t result_value() const { return CasWord{m_max_word}.value(); }

  [[nodiscard]] std::uint64_t fast_reads() const { return m_fast_reads; }

 private:
  std::uint8_t m_wid;
  Phase m_phase{Phase::IDLE};
  bool m_is_write{false};
  std::uint16_t m_value{0};
  std::array<std::uint64_t, REPLICAS> m_seeds{};
  std::uint64_t m_have{0};  ///< bit `rank` set: the word of that replica is in `m_seeds`
  std::size_t m_have_count{0};
  std::uint64_t m_done{0};  ///< bit `rank` set: that replica needs no more CAS
  std::size_t m_done_count{0};
  std::uint64_t m_target{0};
  std::uint64_t m_max_word{0};
  std::uint64_t m_fast_reads{0};
  std::uint64_t m_last_seq{0};  // the proposal floor, which start() does not reset

  void start(bool is_write, std::uint16_t value) {
    m_phase = Phase::QUERY;
    m_is_write = is_write;
    m_value = value;
    m_seeds.fill(0);
    m_have = 0;
    m_have_count = 0;
    m_done = 0;
    m_done_count = 0;
    m_target = 0;
    m_max_word = 0;
  }

  /** Sets the bit of `rank` in the `m_done` mask; a quorum of them completes the operation. */
  void mark_done(std::size_t rank) {
    m_done |= std::uint64_t{1} << rank;
    ++m_done_count;
    if (m_done_count >= QUORUM) {
      m_phase = Phase::DONE;
    }
  }

  /**
   * Ends the query as read_with and write_with do: picks the target from the quorum's answers, or completes a fast
   * read.
   */
  void finish_query() {
    // The newest word among the answers, and how many answers carry its tag.
    std::size_t best = 0;
    std::uint64_t best_bits = 0;
    std::size_t agree = 0;
    for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
      if (((m_have >> rank) & 1U) == 0) {
        continue;
      }
      const std::uint64_t bits = CasWord{m_seeds[rank]}.tag_bits();
      if (agree == 0 || bits > best_bits) {
        best = rank;
        best_bits = bits;
        agree = 1;
      } else if (bits == best_bits) {
        ++agree;
      }
    }
    m_max_word = m_seeds[best];

    if (m_is_write) {
      // Same proposal floor as write_with: the query's max is one bound, the last proposal of this handle is the
      // other. An abandoned attempt can never have its (seq, wid) handed to a different value.
      const std::uint64_t seq = std::max(CasWord{m_max_word}.seq(), m_last_seq) + 1;
      m_last_seq = seq;
      m_target = CasWord::make(seq, m_wid, m_value).raw;
    } else {
      if (abd::detail::fast_read_ok(agree, QUORUM)) {
        ++m_fast_reads;
        m_phase = Phase::DONE;
        return;
      }
      m_target = m_max_word;  // write-back: prevents new-old inversion
    }

    m_phase = Phase::INSTALL;
    // A seed already at or past the target needs no CAS.
    const std::uint64_t target_bits = CasWord{m_target}.tag_bits();
    for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
      if (((m_have >> rank) & 1U) != 0 && CasWord{m_seeds[rank]}.tag_bits() >= target_bits) {
        mark_done(rank);
      }
    }
  }
};

}  // namespace

// (a) The new-old-inversion schedule: a write reaches one replica of the read quorum, the writer stops, a later read
// uses a disjoint majority. The reader's mandatory write-back is what keeps the second read new.
TEST(AbdProtocol, WriteBackPreventsNewOldInversion) {
  Sim sim;
  // Writer (wid 1) queries {0,1,2}, picks tag (1,1)...
  Client writer(1);
  writer.start_write(11);
  for (const std::size_t rank : {0U, 1U, 2U}) {
    writer.deliver_read(sim, rank);
  }
  ASSERT_EQ(writer.phase(), Client::Phase::INSTALL);
  ASSERT_EQ(writer.target(), CasWord::make(1, 1, 11).raw);
  // ...but its CAS reaches only replica 2, then the writer stops.
  writer.deliver_cas(sim, 2);
  ASSERT_NE(writer.phase(), Client::Phase::DONE);
  ASSERT_EQ(sim.read(2), CasWord::make(1, 1, 11).raw);

  // Reader A queries {2,3,4}: max is (1,1) seen once -> fast read forbidden.
  Client reader_a(2);
  reader_a.start_read();
  for (const std::size_t rank : {2U, 3U, 4U}) {
    reader_a.deliver_read(sim, rank);
  }
  ASSERT_EQ(reader_a.phase(), Client::Phase::INSTALL);  // write-back required
  for (const std::size_t rank : {3U, 4U}) {             // replica 2 already carries it
    reader_a.deliver_cas(sim, rank);
  }
  ASSERT_EQ(reader_a.phase(), Client::Phase::DONE);
  EXPECT_EQ(reader_a.fast_reads(), 0U);
  EXPECT_EQ(reader_a.result_value(), 11);

  // Reader B (after A) queries the disjoint majority {0,1,3}: replica 3 carries (1,1) thanks to the write-back of A,
  // so there is no inversion.
  Client reader_b(3);
  reader_b.start_read();
  for (const std::size_t rank : {0U, 1U, 3U}) {
    reader_b.deliver_read(sim, rank);
  }
  EXPECT_EQ(reader_b.result_tag_bits(), CasWord::make(1, 1, 11).tag_bits());
  EXPECT_EQ(reader_b.result_value(), 11);
}

// (b) Two concurrent writers observing the same max seq: the wid tiebreak must make every replica converge to the
// same winner, whatever the delivery order. The late CAS of the loser neither regresses a replica nor loops.
TEST(AbdProtocol, ConcurrentWritersConvergeViaWidTiebreak) {
  Sim sim;
  Client first_writer(1);
  Client second_writer(2);
  first_writer.start_write(101);
  second_writer.start_write(102);
  for (const std::size_t rank : {0U, 1U, 2U}) {
    first_writer.deliver_read(sim, rank);
  }
  for (const std::size_t rank : {2U, 3U, 4U}) {
    second_writer.deliver_read(sim, rank);
  }
  ASSERT_EQ(first_writer.target(), CasWord::make(1, 1, 101).raw);
  ASSERT_EQ(second_writer.target(), CasWord::make(1, 2, 102).raw);  // same seq, higher wid

  // The first writer's round-1 CAS lands at {0,1} only: two installs, one short of a quorum.
  for (const std::size_t rank : {0U, 1U}) {
    first_writer.deliver_cas(sim, rank);
  }
  ASSERT_EQ(first_writer.phase(), Client::Phase::INSTALL);
  ASSERT_EQ(sim.read(0), CasWord::make(1, 1, 101).raw);

  // The second writer's round 1 reaches the same two: it expected an empty word and observes (1,1). It must neither
  // swap nor give up: it adopts and retries.
  for (const std::size_t rank : {0U, 1U}) {
    second_writer.deliver_cas(sim, rank);
  }
  EXPECT_EQ(sim.read(0), CasWord::make(1, 1, 101).raw);  // no install
  EXPECT_EQ(second_writer.phase(), Client::Phase::INSTALL);

  // The second writer's round 2 reaches everyone: {0,1} now expect (1,1) and swap, {2,3,4} are still empty and swap
  // too.
  for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
    second_writer.deliver_cas(sim, rank);
  }
  ASSERT_EQ(second_writer.phase(), Client::Phase::DONE);

  // The first writer's round-1 CAS finally lands at {2,3,4}, after the second writer's. Each observes (1,2) > (1,1)
  // and exits by obsolescence, without installing anything.
  for (const std::size_t rank : {2U, 3U, 4U}) {
    first_writer.deliver_cas(sim, rank);
  }
  EXPECT_EQ(first_writer.phase(), Client::Phase::DONE);
  for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
    EXPECT_EQ(sim.read(rank), CasWord::make(1, 2, 102).raw) << "replica " << rank;
  }
}

// (c) An aborted write must not leave its proposal number for the next write of the same handle to reuse. Attempt 1
// gives up with its tag installed at one replica. The query quorum of attempt 2 misses exactly that replica, so the
// max it sees is the one attempt 1 saw. Deriving seq from the query alone would hand attempt 2 the same (seq, wid)
// for a different value. The obsolescence exit would then retire the replica still holding the old value, leaving
// one tag naming two values.
TEST(AbdProtocol, AbortedWriteDoesNotReuseItsProposalSeq) {
  Sim sim;
  Client writer(1);
  // Attempt 1: query {1,2,3} (all empty) -> (1,1,11).
  writer.start_write(11);
  for (const std::size_t rank : {1U, 2U, 3U}) {
    writer.deliver_read(sim, rank);
  }
  ASSERT_EQ(writer.phase(), Client::Phase::INSTALL);
  const std::uint64_t first = writer.target();
  ASSERT_EQ(first, CasWord::make(1, 1, 11).raw);
  // ...its CAS reaches only replica 0, two short of the quorum. Then the deadline fires and write(v, ms) returns
  // false.
  writer.deliver_cas(sim, 0);
  ASSERT_EQ(sim.read(0), first);
  ASSERT_EQ(writer.phase(), Client::Phase::INSTALL);
  writer.abandon();

  // Attempt 2, same handle, different value, and a query quorum that misses replica 0: the wire tells it nothing
  // about attempt 1.
  writer.start_write(22);
  for (const std::size_t rank : {1U, 2U, 3U}) {
    writer.deliver_read(sim, rank);
  }
  ASSERT_EQ(writer.phase(), Client::Phase::INSTALL);
  EXPECT_GT(CasWord{writer.target()}.seq(), CasWord{first}.seq())
      << "a writer reused an aborted attempt's proposal seq";

  // Round 1 installs at the four empty replicas and teaches it what replica 0 really holds. Round 2 installs there.
  for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
    writer.deliver_cas(sim, rank);
  }
  for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
    writer.deliver_cas(sim, rank);
  }
  EXPECT_EQ(writer.phase(), Client::Phase::DONE);
  for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
    EXPECT_EQ(CasWord{sim.read(rank)}.value(), 22) << "replica " << rank;
  }
  EXPECT_FALSE(sim.tag_value_conflict) << "one (seq, wid) named two different values";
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
TEST(AbdProtocol, RandomizedSchedulesLinearize) {
  // 200 seeds keep the suite fast.
  for (unsigned seed = 0; seed < 200; ++seed) {
    std::mt19937 generator(seed);
    Sim sim;
    std::size_t clock = 0;
    std::vector<HistoryEntry> history;

    struct Runner {
      Client client;
      std::optional<HistoryEntry> pending;
      std::vector<std::size_t> inflight;  // ranks with an unanswered message
    };

    std::vector<Runner> runners;
    runners.reserve(3);
    for (std::uint8_t wid = 1; wid <= 3; ++wid) {
      runners.push_back(Runner{Client(wid), std::nullopt, {}});
    }
    std::uniform_int_distribution<std::size_t> pick_client(0, runners.size() - 1);
    std::uniform_int_distribution<int> coin(0, 1);
    std::uniform_int_distribution<int> lose_reply(0, 3);  // 1 in 4 answers is discarded
    std::uniform_int_distribution<int> give_up(0, 7);     // a write gives up at 1 install step in 8

    for (int step = 0; step < 400; ++step) {
      auto &runner = runners[pick_client(generator)];
      auto &client = runner.client;

      // A client between operations records the one it completed, then starts the next.
      if (client.phase() == Client::Phase::IDLE || client.phase() == Client::Phase::DONE) {
        if (client.phase() == Client::Phase::DONE && runner.pending) {
          runner.pending->end = ++clock;
          runner.pending->tag = Tag{client.result_tag_bits()};
          history.push_back(*runner.pending);
          runner.pending.reset();
        }

        const bool write = coin(generator) == 1;
        if (write) {
          client.start_write(static_cast<std::uint16_t>(step));
        } else {
          client.start_read();
        }
        runner.pending = HistoryEntry{++clock, 0, write, Tag{}};
        runner.inflight = {0, 1, 2, 3, 4};
        continue;
      }

      if (client.phase() == Client::Phase::INSTALL && client.is_write() && give_up(generator) == 0) {
        // write(v, ms) ran out of deadline mid-install: it returns false with its tag possibly installed somewhere,
        // and the same handle goes on to write again. It is recorded like any write still in flight, with end == NEVER,
        // so it constrains nothing. That is what it is: a tag that may be out there, attached to no completed
        // operation.
        runner.pending->end = NEVER;
        runner.pending->tag = Tag{client.result_tag_bits()};
        history.push_back(*runner.pending);
        runner.pending.reset();
        client.abandon();
        runner.inflight.clear();
        continue;
      }

      if (runner.inflight.empty()) {
        if (client.phase() != Client::Phase::INSTALL) {
          continue;  // a query fan-out always reaches the quorum before it empties
        }
        // The round is over without a quorum: the driver opens the next one on every replica not yet done, seeded with
        // what it now knows.
        for (std::size_t rank = 0; rank < REPLICAS; ++rank) {
          if (!client.is_done(rank)) {
            runner.inflight.push_back(rank);
          }
        }
      }

      // One message in flight is delivered, picked at random.
      std::uniform_int_distribution<std::size_t> pick(0, runner.inflight.size() - 1);
      const std::size_t slot = pick(generator);
      const std::size_t rank = runner.inflight[slot];
      runner.inflight.erase(runner.inflight.begin() + static_cast<long>(slot));

      const auto before = client.phase();
      if (before == Client::Phase::QUERY) {
        client.deliver_read(sim, rank);
      } else {
        client.deliver_cas(sim, rank, lose_reply(generator) != 0);
      }
      if (client.phase() != before) {
        runner.inflight.clear();  // the phase changed: its fan-out is over
      }
    }

    // Drain what the step budget cut off. A client only flushes its history entry the next time it is scheduled, so
    // every client is still holding one here. A completed write left unflushed, whose tag a read already returned,
    // would look like a read of a never-written tag.
    for (auto &runner : runners) {
      if (!runner.pending) {
        continue;
      }
      if (runner.client.phase() == Client::Phase::DONE) {
        runner.pending->end = ++clock;
        runner.pending->tag = Tag{runner.client.result_tag_bits()};
        history.push_back(*runner.pending);
      } else if (runner.pending->is_write && runner.client.phase() == Client::Phase::INSTALL) {
        // Still in flight, but it has a tag and may already have installed it somewhere. Record it so reads that saw
        // it resolve, with end == NEVER so it constrains nothing in real-time order (it never completed).
        runner.pending->end = NEVER;
        runner.pending->tag = Tag{runner.client.result_tag_bits()};
        history.push_back(*runner.pending);
      }
      // Anything else is left out, being invisible to the checker: an unfinished read, or a write still in QUERY (no
      // tag picked, nothing installed).
      runner.pending.reset();
    }

    // A schedule that completes almost nothing would satisfy the checker vacuously. Every seed here finishes 40+
    // operations, so this only fires if the client or the step loop stops making progress.
    ASSERT_GE(history.size(), 20U) << "seed " << seed << ": schedule made no progress";
    ASSERT_FALSE(sim.tag_value_conflict) << "seed " << seed << ": one (seq, wid) named two values";
    check_linearizable(history);
    if (::testing::Test::HasFatalFailure()) {
      GTEST_FAIL() << "seed " << seed;
    }
  }
}

// --- the driver against the real primitives ---
// Everything above drives a mirror of the client over a simulated cluster. This one drives the real AtomicRegister
// over the real registers::Register and registers::Batch, on the degenerate single-node cluster. There n = 1 and
// quorum = 1, and every primitive is served from the slot of this node without a wire. It is the one test here that
// would notice a driver which misuses the batch API or mispacks its wire value. It skips where binding a socket to
// a device needs root, the convention of RegisterCreate.SingleNodeServesItsOwnSlots.
TEST(AbdDriver, SingleNodeReadsBackItsWrites) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  auto instance = commpass::Commpass::init("lo");
  abd::AtomicRegister<std::uint16_t> handle(instance, "abd", abd::Plane::MESSAGE);
  EXPECT_EQ(handle.plane(), abd::Plane::MESSAGE);
  EXPECT_EQ(handle.read(), 0U);  // a fresh register: unanimous, so fast
  EXPECT_EQ(handle.fast_reads(), 1U);
  handle.write(7);
  EXPECT_EQ(handle.read(), 7U);
  handle.write(9);
  EXPECT_EQ(handle.read(), 9U);
  EXPECT_EQ(handle.fast_reads(), 3U);  // n == 1: this node is the quorum

  // The deadline overloads take the same path and cannot expire here.
  const auto value = handle.read(std::chrono::milliseconds(50));
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(*value, 9U);
  EXPECT_TRUE(handle.write(11, std::chrono::milliseconds(50)));
  EXPECT_EQ(handle.read(), 11U);

  // with_auto falls back to the message plane when one-sided is unavailable (here: no RDMA backend at all), and
  // registers stay independent.
  auto other = abd::AtomicRegister<std::uint16_t>::with_auto(instance, "abd2");
  EXPECT_EQ(other.plane(), abd::Plane::MESSAGE);
  EXPECT_EQ(other.read(), 0U);
  EXPECT_EQ(handle.read(), 11U);
}

// A moved-from handle must be inert. A defaulted move would leave the source fully operational, because the planes
// are copyable handles, with its own copy of the proposal floor. That is two live handles over one register sharing
// one wid, with a forked floor: the tag reuse the floor prevents, reached through a use-after-move. The destination
// takes the register, and every operation on the source throws.
TEST(AbdDriver, MovedFromHandleIsInert) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const std::string moved_from = "ABD register handle was moved from";
  auto instance = commpass::Commpass::init("lo");
  abd::AtomicRegister<std::uint16_t> source(instance, "abd-move", abd::Plane::MESSAGE);
  source.write(3);
  ASSERT_EQ(source.read(), 3U);

  abd::AtomicRegister<std::uint16_t> moved(std::move(source));
  // The destination owns the register outright: it sees what the source wrote and keeps writing over it. Its
  // proposals came across with it, so a write through the moved-to handle still wins its own reads.
  EXPECT_EQ(moved.plane(), abd::Plane::MESSAGE);
  EXPECT_EQ(moved.read(), 3U);
  moved.write(4);
  EXPECT_EQ(moved.read(), 4U);
  moved.write(5);
  EXPECT_EQ(moved.read(), 5U);
  EXPECT_GT(moved.fast_reads(), 0U);

  // The source is hollow: every operation throws `std::runtime_error` with the one message.
  // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move): the point of the test
  try {
    source.write(6);
    FAIL() << "a write through a moved-from handle must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), moved_from) << "got: " << error.what();
  }
  try {
    (void) source.read();
    FAIL() << "a read through a moved-from handle must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_EQ(std::string(error.what()), moved_from) << "got: " << error.what();
  }

  EXPECT_THROW((void) source.read(std::chrono::milliseconds(50)), std::runtime_error);
  EXPECT_THROW((void) source.write(6, std::chrono::milliseconds(50)), std::runtime_error);
  EXPECT_THROW((void) source.fast_reads(), std::runtime_error);
  EXPECT_THROW((void) source.plane(), std::runtime_error);
  // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)

  // The refusals cost the register nothing: the live handle still round-trips.
  EXPECT_EQ(moved.read(), 5U);
}
