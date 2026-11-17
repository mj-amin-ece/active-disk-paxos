#pragma once

#include "commpass.h"
#include "runtime/registers/register.h"
#include "runtime/registers/tag.h"
#include "utils/policy.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

/*
 * Disk Paxos as a linearizable read/write register over the register primitives of commpass (the programs' layer):
 * the protocol of the other group of the course, built as the project's bonus. The paper is Gafni and Lamport, "Disk
 * Paxos", Distributed Computing 16(1), 2003; its Fig. 1 is the ballot this file implements.
 *
 * The disks are the member nodes. Each client process p owns one block on every disk: the replica slot of a register of
 * its own, so a key has one register per client. A ballot has two phases. In each, p writes its block to every disk
 * and waits for a majority to acknowledge. It then reads the block of every other client from exactly those disks,
 * and waits for all of those reads. Every read of a disk therefore follows p's write to that disk, as the paper's
 * argument needs. A block with a higher ballot (mbal) than p's aborts the ballot.
 *
 * One ballot runs per operation, over the state (tag, value) of a read/write register. The first phase takes the state
 * of the block with the highest bal among the blocks seen, the own block of p included, and applies the operation to
 * it. The second phase writes the result with bal set to the ballot. A write picks its tag once and keeps it across
 * retries, and the APPLY rule installs it only over an older tag, so a retried write is never applied twice.
 *
 * The blocks are written with plain writes, which a late copy could otherwise replay over a newer block. The engine's
 * reply cache prevents it: a replica drops a request of a client on a register whose op id is below the last it
 * executed. A late write can thus only land before p's next write to that disk, never after it.
 *
 * Kept out of scope: recovery after a client restart (the paper's Restart After Failure), and the refresh, catch-up
 * and landing prediction of the Active Disk Paxos register. A retry after an abort waits a randomized backoff.
 *
 * Used by `examples/dp_ycsb.cpp`; pinned by `examples/protocols/tests/disk_paxos_test.cpp`.
 */

namespace disk_paxos {

using commpass::registers::Tag;

/**
 * The block of one client on one disk: dblock in the paper, (mbal, bal, inp), with inp the state of the register. The
 * ballots and the tag are the raw bits of a `Tag` (sequence number, writer id), so they compare as integers and are
 * unique per writer. A bal of 0 is the paper's NotAnInput: no ballot of this client reached the second phase.
 */
template<typename T>
struct __attribute__((packed)) Block {
  std::uint64_t mbal{0};       ///< the client's current ballot
  std::uint64_t bal{0};        ///< the largest ballot in which the client entered the second phase (0: none)
  std::uint64_t value_tag{0};  ///< the tag of the write whose value this is (0: the initial value)
  T value{};                   ///< the state the client tried to commit in ballot bal
};

/** The state a ballot commits: the value and the tag of the write that produced it. */
template<typename T>
struct State {
  std::uint64_t tag{0};
  T value{};
};

namespace rules {

/** Fig. 1: a block read with a ballot above the reader's aborts the reader's ballot. */
template<typename T>
[[nodiscard]] constexpr bool aborts(const Block<T> &seen, std::uint64_t mbal) {
  return seen.mbal > mbal;
}

/**
 * The register's APPLY: a read leaves the state as it is; a write installs its value under its tag, unless the state
 * already holds that tag or a newer one. Then the write is already part of the history.
 */
template<typename T>
[[nodiscard]] constexpr State<T> apply(const State<T> &state, bool is_write, std::uint64_t tag, const T &value) {
  if (!is_write || state.tag >= tag) {
    return state;
  }
  return State<T>{tag, value};
}

/** A majority of `disks`: n / 2 + 1 in integers. */
[[nodiscard]] constexpr std::size_t quorum(std::size_t disks) {
  return (disks / 2) + 1;
}

}  // namespace rules

/** What a handle keeps from one operation to the next: its last ballot, the highest seen, and its last tag. */
struct Floors {
  std::uint64_t rank_counter{0};
  std::uint64_t seen_rank_counter{0};
  std::uint64_t tag_seq{0};
};

/** A request of a round: write the own block to a disk, or read another client's block from one. */
template<typename T>
struct Request {
  bool is_write{false};
  std::size_t client{0};  ///< whose block: the own index for a write
  std::size_t disk{0};
  Block<T> block{};  ///< the block a write installs
};

/**
 * One operation of the register as a state machine without a network. Each phase of the ballot is two rounds. The
 * write round sends the own block to every disk and closes on a majority of acknowledgements. The read round reads the
 * block of every other client from the disks that acknowledged, and closes when all of those reads answered.
 *
 * - `ONE_WRITE`, `ONE_READ`: the first phase, which chooses the state to commit.
 * - `TWO_WRITE`, `TWO_READ`: the second phase, which commits it.
 * - `COMMITTED` and `ABORTED` end the ballot. After an abort, `begin_attempt` starts a ballot with a higher number.
 */
template<typename T>
class Operation {
 public:
  /** Where the ballot stands. */
  enum class Phase : std::uint8_t { ONE_WRITE, ONE_READ, TWO_WRITE, TWO_READ, COMMITTED, ABORTED };

  /**
   * A read (`is_write` false) or a write of `value` by client `self` of `clients`, over `disks` disks, under writer id
   * `wid`. `own` is the client's block for this key and `floors` its numbers; both outlive the operation.
   */
  Operation(bool is_write, const T &value, std::uint16_t wid, std::size_t self, std::size_t clients, std::size_t disks,
            Block<T> &own, Floors &floors)
      : m_is_write(is_write), m_value(value), m_wid(wid), m_self(self), m_clients(clients), m_disks(disks), m_own(own),
        m_floors(floors), m_quorum(rules::quorum(disks)) {
    begin_attempt();
  }

  /** Start Ballot: a ballot number above every number this client used or saw; bal and the state stay. */
  void begin_attempt() {
    const std::uint64_t counter = std::max(m_floors.rank_counter, m_floors.seen_rank_counter) + 1;
    m_floors.rank_counter = counter;
    m_own.mbal = Tag::make(counter, m_wid).raw;
    m_phase = Phase::ONE_WRITE;
    m_acked.clear();
    m_aborting = false;
    m_best = m_own;
    m_max_tag_seq = Tag{m_own.value_tag}.seq();
    ++m_attempts;
  }

  /**
   * The requests of the next round. A write round sends the own block to every disk. A read round reads the blocks of
   * the other clients from every disk that acknowledged the write.
   */
  [[nodiscard]] std::vector<Request<T>> round() const {
    std::vector<Request<T>> requests;
    if (m_phase == Phase::ONE_WRITE || m_phase == Phase::TWO_WRITE) {
      for (std::size_t disk = 0; disk < m_disks; ++disk) {
        requests.push_back(Request<T>{true, m_self, disk, m_own});
      }
      return requests;
    }
    for (std::size_t client = 0; client < m_clients; ++client) {
      if (client == m_self) {
        continue;
      }
      for (const std::size_t disk : m_acked) {
        requests.push_back(Request<T>{false, client, disk, Block<T>{}});
      }
    }
    return requests;
  }

  /** How many answers close the round: a majority of the disks for a write, every request for a read. */
  [[nodiscard]] std::size_t needed() const {
    if (m_phase == Phase::ONE_WRITE || m_phase == Phase::TWO_WRITE) {
      return m_quorum;
    }
    return (m_clients - 1) * m_acked.size();
  }

  /** A disk acknowledged the own block of the write round. */
  void acknowledged(std::size_t disk) {
    if (std::ranges::find(m_acked, disk) == m_acked.end()) {
      m_acked.push_back(disk);
    }
  }

  /** A block read in the read round: it may abort the ballot, and it joins the blocks seen. */
  void seen(const Block<T> &block) {
    m_floors.seen_rank_counter = std::max(m_floors.seen_rank_counter, Tag{block.mbal}.seq());
    if (rules::aborts(block, m_own.mbal)) {
      m_aborting = true;
    }
    if (block.bal > m_best.bal) {
      m_best = block;
    }
    m_max_tag_seq = std::max(m_max_tag_seq, Tag{block.value_tag}.seq());
  }

  /**
   * Close a round. A write round needs a majority of acknowledgements. A read round that saw a higher ballot aborts;
   * otherwise the first phase chooses the state and moves on, and the second phase commits.
   */
  void end_round() {
    if (m_phase == Phase::ONE_WRITE || m_phase == Phase::TWO_WRITE) {
      assert(m_acked.size() >= m_quorum && "a write round closes on a majority");
      m_phase = m_phase == Phase::ONE_WRITE ? Phase::ONE_READ : Phase::TWO_READ;
      return;
    }
    if (m_aborting) {
      m_phase = Phase::ABORTED;
      return;
    }
    if (m_phase == Phase::TWO_READ) {
      m_phase = Phase::COMMITTED;
      return;
    }
    choose();
  }

  /** Where the ballot stands. */
  [[nodiscard]] Phase phase() const { return m_phase; }

  /** The state the ballot commits, once its first phase chose it: the value a committed read returns. */
  [[nodiscard]] State<T> target() const { return State<T>{m_own.value_tag, m_own.value}; }

  /** The ballot number of the current attempt. */
  [[nodiscard]] std::uint64_t ballot() const { return m_own.mbal; }

  /** The tag of a write, once the first phase of its first ballot chose it (0 before, and for a read). */
  [[nodiscard]] std::uint64_t write_tag() const { return m_tag; }

  /** The ballots started so far: 1 plus the aborts. */
  [[nodiscard]] std::uint64_t attempts() const { return m_attempts; }

  /** Whether this operation is a write. */
  [[nodiscard]] bool is_write() const { return m_is_write; }

 private:
  /**
   * The end of the first phase: the state of the block with the largest bal among the blocks seen, the own block
   * included, then the operation applied to it. A write picks its tag here, on its first ballot only.
   */
  void choose() {
    const State<T> state = m_best.bal == 0 ? State<T>{} : State<T>{m_best.value_tag, m_best.value};
    if (m_is_write && m_tag == 0) {
      const std::uint64_t seq = std::max(m_floors.tag_seq, m_max_tag_seq) + 1;
      m_floors.tag_seq = seq;
      m_tag = Tag::make(seq, m_wid).raw;
    }
    const State<T> next = rules::apply(state, m_is_write, m_tag, m_value);
    m_own.bal = m_own.mbal;
    m_own.value_tag = next.tag;
    m_own.value = next.value;
    m_phase = Phase::TWO_WRITE;
    m_acked.clear();
  }

  bool m_is_write;
  T m_value;
  std::uint16_t m_wid;
  std::size_t m_self;
  std::size_t m_clients;
  std::size_t m_disks;
  Block<T> &m_own;
  Floors &m_floors;
  std::size_t m_quorum;

  Phase m_phase{Phase::ONE_WRITE};
  std::vector<std::size_t> m_acked;
  bool m_aborting{false};
  Block<T> m_best{};
  std::uint64_t m_max_tag_seq{0};
  std::uint64_t m_tag{0};
  std::uint64_t m_attempts{0};
};

/** The window of the first retry after an abort: about one round trip of a datacenter LAN. */
inline constexpr std::chrono::microseconds DEFAULT_BACKOFF_BASE{20};

/** The widest window of a retry, whatever the aborts of the operation. */
inline constexpr std::chrono::microseconds DEFAULT_BACKOFF_CAP{2000};

/** The backoff after an aborted ballot: the paper's leader election, approximated by spreading the retries apart. */
struct Backoff {
  std::chrono::microseconds base{DEFAULT_BACKOFF_BASE};  ///< the window of the first retry
  std::chrono::microseconds cap{DEFAULT_BACKOFF_CAP};    ///< the widest window
};

/** What a handle counted, over its life. */
struct Statistics {
  std::uint64_t operations{0};  ///< operations completed
  std::uint64_t reads{0};       ///< of which reads
  std::uint64_t attempts{0};    ///< ballots started: operations and aborts
  std::uint64_t aborts{0};      ///< ballots aborted, each followed by a backoff
  std::uint64_t rounds{
      0};  ///< rounds that sent requests: a write round and, with other clients, a read round per phase
};

/**
 * A linearizable read/write register by Disk Paxos over the message plane of commpass, for client `self` of `clients`.
 * The key is one register per client, named by `block_names` in client order, the same on every node: the client's
 * blocks. One operation at a time per handle: the blocking `read` and `write`, or `read_async` and `write_async`, whose
 * callback runs on the loop thread. The handle neither copies nor moves, because its callbacks hold its address.
 */
template<typename T>
class DiskPaxosRegister {
  static_assert(std::is_trivially_copyable_v<T>, "register values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "a read constructs its value");
  static_assert(sizeof(Block<T>) <= commpass::registers::MAX_VALUE_SIZE, "a block travels in one packet");

 public:
  /** The completion of an asynchronous operation: the value a read returned, or the written value for a write. */
  using Done = std::function<void(const T &)>;

  /**
   * Create the blocks of one key, between `init` and `run`, on every node in the same way. Throws `std::logic_error`
   * when `self` is not below the number of names. The engine throws `ConfigError` (`register-config`) when a name is
   * taken or the cluster has no member.
   */
  DiskPaxosRegister(commpass::Commpass &instance, const std::vector<std::string> &block_names, std::size_t self,
                    Backoff backoff = {})
      : m_instance(instance), m_self(checked_index(self, block_names.size())), m_backoff(backoff),
        m_random(std::hash<std::string>{}(block_names[m_self])) {
    m_blocks.reserve(block_names.size());
    for (const std::string &name : block_names) {
      m_blocks.push_back(instance.create_register<Block<T>>(name, {.plane = commpass::registers::Plane::MESSAGE}));
    }
    m_batches.resize(block_names.size());
  }

  DiskPaxosRegister(const DiskPaxosRegister &) = delete;
  DiskPaxosRegister &operator=(const DiskPaxosRegister &) = delete;
  DiskPaxosRegister(DiskPaxosRegister &&) = delete;
  DiskPaxosRegister &operator=(DiskPaxosRegister &&) = delete;

  /** Stops the backoff timer, whose body holds this handle's address. */
  ~DiskPaxosRegister() {
    if (m_timer.valid()) {
      m_timer.stop();
    }
  }

  /**
   * Read linearizably, stepping the loop until the value is in. From the loop thread, outside its callbacks. Throws
   * `std::logic_error` when an operation of this handle is in flight, and `std::runtime_error` when a write round
   * finds no majority of disks.
   */
  [[nodiscard]] T read() {
    std::optional<T> result;
    start(false, T{}, [&result](const T &value) { result = value; });
    while (!result.has_value()) {
      (void) m_instance.step();
    }
    return *result;
  }

  /** Write linearizably, stepping the loop until the write committed. The rules and the throws are those of `read`. */
  void write(const T &value) {
    bool done = false;
    start(true, value, [&done](const T &) { done = true; });
    while (!done) {
      (void) m_instance.step();
    }
  }

  /**
   * Start a read and return at once; `on_done` runs on the loop thread with the value. It may run before this returns
   * (a single-node cluster serves inline). Throws `std::logic_error` when an operation of this handle is in flight.
   */
  void read_async(Done on_done) { start(false, T{}, std::move(on_done)); }

  /** Start a write and return at once. The rules and the throws are those of `read_async`. */
  void write_async(const T &value, Done on_done) { start(true, value, std::move(on_done)); }

  /** Whether an operation of this handle is in flight. */
  [[nodiscard]] bool busy() const { return m_operation.has_value(); }

  /** What this handle counted. */
  [[nodiscard]] const Statistics &statistics() const { return m_statistics; }

  /** The disks: the MEMBER-role nodes. */
  [[nodiscard]] std::size_t disks() const { return m_blocks[m_self].replicas(); }

  /**
   * The register of the blocks of client `client`, for a test that plays another client's block. Writing the own
   * block through it breaks the protocol. Throws `std::logic_error` when `client` is not below the number of blocks.
   */
  [[nodiscard]] commpass::registers::Register<Block<T>> &block_register(std::size_t client) {
    return m_blocks[checked_index(client, m_blocks.size())];
  }

 private:
  /** `index`, when it names one of `count` blocks. Throws `std::logic_error` otherwise. */
  static std::size_t checked_index(std::size_t index, std::size_t count) {
    if (index >= count) {
      throw std::logic_error("disk paxos: the client index is not below the number of blocks");
    }
    return index;
  }

  /** Start an operation: its first ballot and its first round. */
  void start(bool is_write, const T &value, Done on_done) {
    if (m_operation.has_value()) {
      throw std::logic_error("disk paxos: one operation at a time per register handle");
    }
    m_on_done = std::move(on_done);
    m_written = value;
    m_attempt_in_operation = 0;
    m_operation.emplace(is_write, value, m_blocks[m_self].wid(), m_self, m_blocks.size(), disks(), m_own, m_floors);
    issue_round();
  }

  /**
   * The next round on fresh batches. A write round is one batch on the own block; a read round is one batch per other
   * client, each over the disks that acknowledged the write. A read round with no other client closes at once.
   */
  void issue_round() {
    assert(m_operation.has_value() && "a round belongs to an operation");
    const std::vector<Request<T>> requests = m_operation->round();
    for (auto &batch : m_batches) {
      batch.reset();  // the previous round completed: its handles end here
    }
    m_round_failed = false;
    if (requests.empty()) {
      m_pending = 0;
      close_round();
      return;
    }
    // An engine that refuses a batch ends the operation before the throw, so the handle is not left busy.
    try {
      send_round(requests);
    } catch (...) {
      m_awaiting = false;
      abandon();
      throw;
    }
    ++m_statistics.rounds;  // a round that sends nothing costs no round trip, and is not counted
    if (m_pending == 0) {
      close_round();
    }
  }

  /** Put the round's requests on one batch per client register, then await each batch. */
  void send_round(const std::vector<Request<T>> &requests) {
    assert(m_operation.has_value() && "a round belongs to an operation");
    std::vector<std::size_t> touched;
    for (const Request<T> &request : requests) {
      auto &slot = m_batches[request.client];
      if (!slot.has_value()) {
        touched.push_back(request.client);
      }
      auto &batch = slot.has_value() ? *slot : slot.emplace(m_blocks[request.client].batch());
      if (request.is_write) {
        batch.write(request.disk, request.block);
      } else {
        batch.read(request.disk);
      }
    }

    m_requests = requests;
    m_pending = touched.size();
    // A write round is one batch that needs a majority; a read round's answers split evenly over its batches.
    const std::size_t per_batch = m_operation->needed() / touched.size();
    // A batch may complete inside its own await_async, since a single node serves inline. The round then closes in
    // issue_round, after this loop, which still reads the batches the close would reset.
    m_awaiting = true;
    for (const std::size_t client : touched) {
      if (auto &batch = m_batches[client]; batch.has_value()) {
        batch->await_async(per_batch, [this](bool completed) { on_batch(completed); });
      }
    }
    m_awaiting = false;
  }

  /** One batch of the round completed; the round closes when all of them did. */
  void on_batch(bool completed) {
    if (!completed) {
      m_round_failed = true;
    }
    if (--m_pending == 0 && !m_awaiting) {
      close_round();
    }
  }

  /**
   * Feed the round's answers to the operation and step it. A write round without a majority throws; a read round
   * whose batch failed (a disk stopped answering) aborts the ballot, which retries over the disks that answer.
   */
  void close_round() {
    assert(m_operation.has_value() && "a round belongs to an operation");
    const bool write_round = !m_requests.empty() && m_requests.front().is_write;
    if (m_round_failed && write_round) {
      abandon();
      throw std::runtime_error("disk paxos: no majority of disks acknowledged a block");
    }
    if (m_round_failed) {
      m_requests.clear();
      back_off();
      return;
    }

    for (const Request<T> &request : m_requests) {
      const auto &batch = m_batches[request.client];
      if (!batch.has_value() || !batch->ok(request.disk)) {
        continue;
      }
      if (request.is_write) {
        m_operation->acknowledged(request.disk);
      } else {
        m_operation->seen(batch->value(request.disk));
      }
    }
    m_requests.clear();
    m_operation->end_round();

    switch (m_operation->phase()) {
      case Operation<T>::Phase::COMMITTED: finish(); return;
      case Operation<T>::Phase::ABORTED: back_off(); return;
      case Operation<T>::Phase::ONE_WRITE:
      case Operation<T>::Phase::ONE_READ:
      case Operation<T>::Phase::TWO_WRITE:
      case Operation<T>::Phase::TWO_READ: issue_round(); return;
    }
  }

  /** A ballot aborted: retry after a random delay in a window that doubles per abort, up to the cap. */
  void back_off() {
    ++m_statistics.aborts;
    std::int64_t window = m_backoff.base.count();
    for (std::uint64_t doubling = 0; doubling < m_attempt_in_operation && window < m_backoff.cap.count(); ++doubling) {
      window *= 2;
    }
    window = std::min<std::int64_t>(window, m_backoff.cap.count());
    ++m_attempt_in_operation;
    const std::int64_t delay = std::uniform_int_distribution<std::int64_t>(0, window)(m_random);
    if (delay == 0) {
      retry();
      return;
    }

    const auto after = std::chrono::microseconds(delay);
    if (m_timer.valid()) {
      m_timer.arm(after);
    } else {
      m_timer = m_instance.timeout(after, commpass::async::Policy::AUTO, [this] { retry(); });
    }
  }

  /** End the operation in flight without completing it, before a throw: the handle can start another. */
  void abandon() {
    if (m_operation.has_value()) {
      m_statistics.attempts += m_operation->attempts();
    }
    m_operation.reset();
    m_on_done = nullptr;
    m_requests.clear();
    for (auto &batch : m_batches) {
      batch.reset();
    }
  }

  /** The next ballot of the operation in flight, with a higher number. */
  void retry() {
    assert(m_operation.has_value() && "a retry belongs to an operation");
    m_operation->begin_attempt();
    issue_round();
  }

  /** The operation committed: end it, then hand its value to the callback, which may start the next one. */
  void finish() {
    assert(m_operation.has_value() && "a commit belongs to an operation");
    const bool was_write = m_operation->is_write();
    const T result = was_write ? m_written : m_operation->target().value;
    m_statistics.attempts += m_operation->attempts();
    m_operation.reset();
    for (auto &batch : m_batches) {
      batch.reset();
    }
    ++m_statistics.operations;
    if (!was_write) {
      ++m_statistics.reads;
    }
    const Done on_done = std::move(m_on_done);
    m_on_done = nullptr;
    on_done(result);
  }

  commpass::Commpass &m_instance;
  std::size_t m_self;
  Backoff m_backoff;
  std::mt19937_64 m_random;
  std::vector<commpass::registers::Register<Block<T>>> m_blocks;
  std::vector<std::optional<commpass::registers::Batch<Block<T>>>> m_batches;
  Block<T> m_own{};
  Floors m_floors;
  commpass::async::TimerHandle m_timer;

  std::optional<Operation<T>> m_operation;
  std::vector<Request<T>> m_requests;
  std::size_t m_pending{0};
  bool m_awaiting{false};
  bool m_round_failed{false};
  Done m_on_done;
  T m_written{};
  std::uint64_t m_attempt_in_operation{0};
  Statistics m_statistics;
};

}  // namespace disk_paxos
