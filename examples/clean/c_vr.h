#pragma once
// VR-C, the protocol: Viewstamped Replication's normal case on commpass, the paper's replication benchmark on the
// current API. One source serves three roles, chosen by position in the peer list: the primary, the backups, and the
// client nodes that drive a closed loop of `load` logical clients each. Every replica does the work an Electrode
// replica does. It appends each op to a log and executes the committed ops, and the primary sends an explicit COMMIT
// whenever the commit point advances. The PREPARE_OK votes go through the library's keyed quorum: one tally per op
// number, fired once on the f-th distinct backup. The paper's program counted a vote mask by hand; this is the one
// difference in shape from it. The view change is in the full example (examples/protocols/vr_replica.h). This is
// example code, not library code.

#include "commpass.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

namespace cvr {

inline constexpr std::size_t OP_BYTES = 64;              // an op's payload in a message and in the log, in bytes
inline constexpr std::size_t WINDOW = 4096;              // in-flight ops the primary tracks: the quorum's rounds
inline constexpr std::size_t MAX_CLIENTS = 2048;         // logical clients across all client nodes
inline constexpr std::size_t REORDER_BUFFER_SLOTS = 64;  // backup-side reorder window

/** The five message kinds of the normal case. */
enum class MsgType : std::uint8_t { REQ, PREPARE, PREPARE_OK, COMMIT, REPLY };

/** One message, every kind, packed as the paper's wire format: the fields a kind does not use travel as zeros. */
struct __attribute__((packed)) VrMessage {
  MsgType type{};
  std::uint64_t view{};
  std::uint64_t op_number{};
  std::uint64_t commit_number{};
  std::uint32_t client_id{};
  std::uint32_t req_number{};
  std::uint8_t op[OP_BYTES]{};
};

/** The run's shape, the same on every node (the argv the harness passes to all). */
struct Config {
  commpass::Commpass::RemoteNodesList peers;
  std::uint64_t requests{};
  std::uint32_t load{};
  std::chrono::milliseconds retransmit{};
  std::size_t replicas{};
};

/** The primary's window entry: the op in flight at `op % WINDOW`, quorate when the keyed quorum fired for it. */
struct OpSlot {
  std::uint64_t op{0};
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  bool quorate{false};
  bool committed{false};
};

/** The primary's client table entry: the last request, its op, the cached reply, the node that asked. */
struct ClientEntry {
  std::uint32_t last_req_number{0};
  std::uint64_t op_number{0};
  bool committed{false};
  std::uint8_t cached_reply[OP_BYTES]{};
  commpass::net::Position from;
};

/** A backup's buffered out-of-order PREPARE. */
struct ReorderEntry {
  std::uint64_t op_number{0};  // 0 = empty slot
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::uint64_t commit_number{0};
  std::uint8_t op[OP_BYTES]{};
};

/** An entry of a replica's log. */
struct LogEntry {
  std::uint64_t op{0};
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::array<std::uint8_t, OP_BYTES> payload{};
};

/** A replica's state. The replica holds it on the heap, behind a shared pointer. */
struct State {
  std::uint64_t view{0};
  std::uint64_t op_number{0};
  std::uint64_t commit_number{0};
  std::array<OpSlot, WINDOW> window{};
  std::array<ClientEntry, MAX_CLIENTS> client_table{};
  std::array<ReorderEntry, REORDER_BUFFER_SLOTS> reorder_buffer{};
  std::vector<LogEntry> log;           // every replica: the append-only log
  std::vector<std::uint64_t> applied;  // every replica: the state machine
};

/** What a request is to the primary's client table. */
enum class Dedup : std::uint8_t { NEW, STALE, IN_FLIGHT_REPLAY, COMMITTED_REPLAY };

/** The client table's verdict on request `req_number`, read against its client's `entry`. */
inline Dedup dedup(const ClientEntry &entry, std::uint32_t req_number) {
  if (req_number > entry.last_req_number) {
    return Dedup::NEW;
  }
  if (req_number < entry.last_req_number) {
    return Dedup::STALE;
  }
  return entry.committed ? Dedup::COMMITTED_REPLAY : Dedup::IN_FLIGHT_REPLAY;
}

/**
 * Advances the commit point over the consecutive quorate ops and marks them committed.
 * \return the new commit point
 */
inline std::uint64_t advance_commit(std::array<OpSlot, WINDOW> &window, std::uint64_t commit_number,
                                    std::uint64_t op_number) {
  while (commit_number < op_number) {
    OpSlot &slot = window[(commit_number + 1) % WINDOW];
    if (slot.op != commit_number + 1 || !slot.quorate) {
      break;
    }
    slot.committed = true;
    ++commit_number;
  }
  return commit_number;
}

/** One replica: the primary (index 0) or a backup, its routines registered at construction, driven by the instance's
 * loop. */
class Replica {
 public:
  /** Builds the replica at `index` of `config.peers` on `instance` and registers its routines: the primary's for index
   * 0, a backup's otherwise. */
  Replica(commpass::Commpass &instance, const Config &config, std::size_t index)
      : m_instance(instance), m_backend(instance.backend()), m_config(config), m_state(std::make_shared<State>()) {
    for (std::size_t i = 0; i < config.replicas; ++i) {
      m_replicas.push_back(instance.cluster().position(config.peers[i].first));
    }
    if (index == 0) {
      start_primary();
    } else {
      start_backup();
    }
  }

  /** The last op opened (the primary) or accepted (a backup). */
  [[nodiscard]] std::uint64_t op_number() const noexcept { return m_state->op_number; }

  /** The commit point. */
  [[nodiscard]] std::uint64_t commit_number() const noexcept { return m_state->commit_number; }

  /** The ops applied to the state machine. */
  [[nodiscard]] std::size_t applied() const noexcept { return m_state->applied.size(); }

 private:
  using Position = commpass::net::Position;

  void to_backups(VrMessage &message) {
    for (std::size_t i = 1; i < m_replicas.size(); ++i) {
      (void) m_backend.send(m_replicas[i], message);
    }
  }

  void log_append(std::uint64_t op_number, std::uint32_t client_id, std::uint32_t req_number,
                  const std::uint8_t *payload) {
    LogEntry entry{op_number, client_id, req_number, {}};
    std::memcpy(entry.payload.data(), payload, OP_BYTES);
    m_state->log.push_back(entry);
  }

  /** Registers the primary's routines: the REQ dispatch, and the keyed quorum of PREPARE_OKs that runs the commit
   * cascade when it fires. */
  void start_primary() {
    m_instance.receive<VrMessage>([](Position, const VrMessage &message) { return message.type == MsgType::REQ; },
                                  [this](Position from, VrMessage &message) { on_request(from, message); });

    // f distinct backups per op number, the window as the rounds: fires once per op, on the f-th vote.
    const std::size_t min_votes = (m_config.replicas - 1) / 2;
    m_instance.quorum<VrMessage>(
        min_votes, [](const VrMessage &message) { return message.op_number; },
        [](Position, const VrMessage &message) { return message.type == MsgType::PREPARE_OK; },
        [this](Position, VrMessage &prepare_ok) { on_quorum(prepare_ok.op_number); }, WINDOW);
  }

  /** Handles a REQ by the client table's verdict: it is dropped, answered from the cache, prepared again, or opened as
   * a new op. */
  void on_request(Position from, VrMessage &request) {
    if (request.client_id >= MAX_CLIENTS) {
      return;
    }

    ClientEntry &entry = m_state->client_table[request.client_id];
    entry.from = from;
    switch (dedup(entry, request.req_number)) {
      case Dedup::STALE: return;

      case Dedup::COMMITTED_REPLAY: {  // the cached reply, once more
        VrMessage reply{};
        reply.type = MsgType::REPLY;
        reply.view = m_state->view;
        reply.op_number = entry.op_number;
        reply.commit_number = m_state->commit_number;
        reply.client_id = request.client_id;
        reply.req_number = request.req_number;
        std::memcpy(reply.op, entry.cached_reply, OP_BYTES);
        (void) m_backend.send(from, reply);
        return;
      }

      case Dedup::IN_FLIGHT_REPLAY: {  // the same op, prepared again
        VrMessage prepare = request;
        prepare.type = MsgType::PREPARE;
        prepare.view = m_state->view;
        prepare.op_number = entry.op_number;
        prepare.commit_number = m_state->commit_number;
        to_backups(prepare);
        return;
      }

      case Dedup::NEW: {  // a new op: into the window, the client table and the log, then prepared
        const std::uint64_t op_number = ++m_state->op_number;
        OpSlot &slot = m_state->window[op_number % WINDOW];
        slot = OpSlot{.op = op_number,
                      .client_id = request.client_id,
                      .req_number = request.req_number,
                      .quorate = false,
                      .committed = false};
        entry.last_req_number = request.req_number;
        entry.op_number = op_number;
        entry.committed = false;
        std::memset(entry.cached_reply, 0, OP_BYTES);
        log_append(op_number, request.client_id, request.req_number, request.op);

        VrMessage prepare = request;
        prepare.type = MsgType::PREPARE;
        prepare.view = m_state->view;
        prepare.op_number = op_number;
        prepare.commit_number = m_state->commit_number;
        to_backups(prepare);
        return;
      }
    }
  }

  /** Handles the quorum firing for `op_number`: marks the slot quorate and advances the commit point. When the point
   * moved, it sends a COMMIT to the backups, then executes the committed ops and replies to their clients. */
  void on_quorum(std::uint64_t op_number) {
    OpSlot &slot = m_state->window[op_number % WINDOW];
    if (slot.op != op_number) {
      return;  // a round of an op the window no longer holds
    }

    slot.quorate = true;
    const std::uint64_t before = m_state->commit_number;
    m_state->commit_number = advance_commit(m_state->window, m_state->commit_number, m_state->op_number);
    if (m_state->commit_number == before) {
      return;
    }

    VrMessage commit{};
    commit.type = MsgType::COMMIT;
    commit.view = m_state->view;
    commit.op_number = m_state->commit_number;
    commit.commit_number = m_state->commit_number;
    to_backups(commit);

    // Every op the commit point passed is executed, and its client gets the reply.
    for (std::uint64_t committed = before + 1; committed <= m_state->commit_number; ++committed) {
      const OpSlot &committed_slot = m_state->window[committed % WINDOW];
      m_state->applied.push_back(committed);  // execute
      ClientEntry &entry = m_state->client_table[committed_slot.client_id];
      VrMessage reply{};
      reply.type = MsgType::REPLY;
      reply.view = m_state->view;
      reply.op_number = committed;
      reply.commit_number = m_state->commit_number;
      reply.client_id = committed_slot.client_id;
      reply.req_number = committed_slot.req_number;
      if (entry.op_number == committed) {
        std::memcpy(entry.cached_reply, reply.op, OP_BYTES);
        entry.committed = true;
      }
      if (entry.from.known()) {
        (void) m_backend.send(entry.from, reply);
      }
    }
  }

  /** Registers a backup's routines: one accepts the PREPAREs in order and acknowledges them, the other applies the
   * COMMITs. */
  void start_backup() {
    m_instance.receive<VrMessage>([](Position, const VrMessage &message) { return message.type == MsgType::PREPARE; },
                                  [this](Position from, VrMessage &message) { on_prepare(from, message); });
    m_instance.receive<VrMessage>([](Position, const VrMessage &message) { return message.type == MsgType::COMMIT; },
                                  [this](Position, VrMessage &commit) {
                                    m_state->commit_number = std::max(m_state->commit_number, commit.commit_number);
                                    apply_committed();
                                  });
  }

  void apply_committed() {  // execute every committed, accepted op
    const std::uint64_t target = std::min(m_state->commit_number, m_state->op_number);
    while (m_state->applied.size() < target) {
      m_state->applied.push_back(m_state->applied.size() + 1);
    }
  }

  void send_ok(Position primary, std::uint64_t op_number) {
    VrMessage prepare_ok{};
    prepare_ok.type = MsgType::PREPARE_OK;
    prepare_ok.view = m_state->view;
    prepare_ok.op_number = op_number;
    (void) m_backend.send(primary, prepare_ok);
  }

  /** Handles a PREPARE: a duplicate is acknowledged again, one ahead of a gap is buffered, and the next op is logged
   * and acknowledged with its buffered successors. */
  void on_prepare(Position from, VrMessage &prepare) {
    m_state->commit_number = std::max(m_state->commit_number, prepare.commit_number);
    apply_committed();

    const std::uint64_t op_number = prepare.op_number;
    if (op_number <= m_state->op_number) {  // a duplicate: re-ack
      send_ok(from, op_number);
      return;
    }

    if (op_number != m_state->op_number + 1) {  // a gap: buffer, no ack yet
      ReorderEntry &slot = m_state->reorder_buffer[op_number % REORDER_BUFFER_SLOTS];
      if (slot.op_number == 0 || slot.op_number == op_number) {
        slot = ReorderEntry{.op_number = op_number,
                            .client_id = prepare.client_id,
                            .req_number = prepare.req_number,
                            .commit_number = prepare.commit_number,
                            .op = {}};
        std::memcpy(slot.op, prepare.op, OP_BYTES);
      }
      return;
    }

    // The next op in order: logged and acknowledged.
    m_state->op_number = op_number;
    log_append(op_number, prepare.client_id, prepare.req_number, prepare.op);
    send_ok(from, op_number);
    for (;;) {  // the buffered successors, in order
      ReorderEntry &next = m_state->reorder_buffer[(m_state->op_number + 1) % REORDER_BUFFER_SLOTS];
      if (next.op_number != m_state->op_number + 1) {
        break;
      }
      m_state->commit_number = std::max(m_state->commit_number, next.commit_number);
      m_state->op_number = next.op_number;
      log_append(next.op_number, next.client_id, next.req_number, next.op);
      send_ok(from, next.op_number);
      next.op_number = 0;
    }
    apply_committed();
  }

  commpass::Commpass &m_instance;
  commpass::backends::Backend &m_backend;
  const Config &m_config;
  std::shared_ptr<State> m_state;
  std::vector<Position> m_replicas;
};

/** A client node: `load` logical clients in a closed loop against the primary, driven by the instance's loop and
 * `scan_retransmissions`. */
class ClientNode {
 public:
  /** Builds client node `client_node` on `instance` and registers its REPLY routine. Its logical clients' ids start at
   * `client_node * load`. */
  ClientNode(commpass::Commpass &instance, const Config &config, std::uint32_t client_node)
      : m_backend(instance.backend()), m_config(config), m_id_base(client_node * config.load),
        m_primary(instance.cluster().position(config.peers[0].first)), m_in_flight(config.load),
        m_alive(config.load, 0), m_send_time(config.load), m_next_req(config.load, 1) {
    instance.receive<VrMessage>(
        [this](commpass::net::Position, const VrMessage &reply) {
          return reply.type == MsgType::REPLY && reply.client_id >= m_id_base
              && reply.client_id < m_id_base + m_config.load;
        },
        [this](commpass::net::Position, VrMessage &reply) { on_reply(reply); });
  }

  /** Starts the clock and primes the window: issues `load` requests, capped at `requests`. */
  void begin() {
    m_measurement_start = std::chrono::steady_clock::now();
    const auto initial = static_cast<std::uint32_t>(std::min<std::uint64_t>(m_config.load, m_config.requests));
    for (std::uint32_t client = 0; client < initial; ++client) {
      issue_new(client);
    }
  }

  /** Sends again every request unanswered for the retransmit interval. The driver calls this between steps. */
  void scan_retransmissions() {
    const auto now = std::chrono::steady_clock::now();
    for (std::uint32_t client = 0; client < m_config.load; ++client) {
      if (m_alive[client] != 0 && now - m_send_time[client] > m_config.retransmit) {
        m_send_time[client] = now;
        (void) m_backend.send(m_primary, m_in_flight[client]);
      }
    }
  }

  /** The requests answered so far. */
  [[nodiscard]] std::uint64_t completed() const noexcept { return m_completed.load(std::memory_order_relaxed); }

  /** The round trips, in order of completion. */
  [[nodiscard]] const std::vector<double> &rtts() const noexcept { return m_rtts; }

  /** Seconds since `begin`. */
  [[nodiscard]] double elapsed() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_measurement_start).count();
  }

  /** The completed count, for the watchdog. */
  [[nodiscard]] const std::atomic<std::uint64_t> &completed_counter() const noexcept { return m_completed; }

 private:
  void issue_new(std::uint32_t client) {
    VrMessage &request = m_in_flight[client];
    request = {};
    request.type = MsgType::REQ;
    request.client_id = m_id_base + client;
    request.req_number = m_next_req[client]++;
    m_send_time[client] = std::chrono::steady_clock::now();
    m_alive[client] = 1;
    (void) m_backend.send(m_primary, request);
    ++m_issued;
  }

  void on_reply(const VrMessage &reply) {
    const std::uint32_t client = reply.client_id - m_id_base;
    if (reply.req_number != m_in_flight[client].req_number || m_alive[client] == 0) {
      return;
    }
    m_rtts.push_back(
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - m_send_time[client]).count());
    m_completed.fetch_add(1, std::memory_order_relaxed);
    m_alive[client] = 0;
    if (m_issued < m_config.requests) {
      issue_new(client);
    }
  }

  commpass::backends::Backend &m_backend;
  const Config &m_config;
  const std::uint32_t m_id_base;
  const commpass::net::Position m_primary;
  std::vector<VrMessage> m_in_flight;

  /** By logical client: 1 while its request is unanswered. A byte per flag, as in the full example. */
  std::vector<char> m_alive;
  std::vector<std::chrono::steady_clock::time_point> m_send_time;
  std::vector<std::uint32_t> m_next_req;
  std::vector<double> m_rtts;
  std::atomic<std::uint64_t> m_completed{0};
  std::uint64_t m_issued{0};
  std::chrono::steady_clock::time_point m_measurement_start;
};

}  // namespace cvr
