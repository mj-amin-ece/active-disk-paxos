// VR-C: Viewstamped Replication (normal case) on commpass, the binary of the
// paper's replication study. One source, three roles chosen by position in
// the peer list: the primary, the backups, and the client nodes that drive a
// closed loop of `load` logical clients each. Electrode-equal work on every
// replica: a real per-op log, execution of committed ops, and an explicit
// COMMIT broadcast whenever the commit point advances.
//
//   c_vr <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...
#include "../vr_harness.h"

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <unistd.h>

using namespace commpass;
using commpass::net::Message;
using commpass::system::RemoteSystem;

// ---- protocol constants and messages -----------------------------------------
inline constexpr std::size_t OP_BYTES = 64;
inline constexpr std::size_t WINDOW = 4096;     // in-flight ops the primary tracks
inline constexpr std::size_t MAX_CLIENTS = 2048;// logical clients across all client nodes
inline constexpr std::size_t MAX_BACKUPS = 64;  // the vote bitmask is a uint64_t
inline constexpr std::size_t REORDER_BUF = 64;  // backup-side reorder window

enum class MsgType : std::uint8_t { REQ,
                                    PREPARE,
                                    PREPARE_OK,
                                    COMMIT,
                                    REPLY };

struct __attribute__((packed)) VrMessage {
  MsgType type{};
  std::uint64_t view{};
  std::uint64_t op_number{};
  std::uint64_t commit_number{};
  std::uint32_t client_id{};
  std::uint32_t req_number{};
  std::uint8_t op[OP_BYTES]{};
};

// ---- primary state: the in-flight window and the client table ----------------
struct OpSlot {
  std::uint64_t op{0};// the op occupying this slot (op % WINDOW)
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::uint64_t vote_mask{0};// backups that have voted
  bool committed{false};
};

enum class DedupAction : std::uint8_t { NEW,
                                        STALE,
                                        IN_FLIGHT_REPLAY,
                                        COMMITTED_REPLAY };

struct __attribute__((packed)) ClientEntry {
  std::uint32_t last_req_number{0};
  std::uint64_t op_number{0};           // op assigned to last_req_number (0 = none)
  bool committed{false};                // op_number committed: cached_reply is valid
  std::uint8_t cached_reply[OP_BYTES]{};// the REPLY to resend on a retransmission
  std::uint32_t client_ip{0};           // the issuing node, for the commit-time REPLY
};

struct __attribute__((packed)) ReorderEntry {
  std::uint64_t op_number{0};// 0 = empty slot
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::uint64_t commit_number{0};
  std::uint64_t view{0};
  std::uint8_t op[OP_BYTES]{};
};

struct LogEntry {
  std::uint64_t op{0};
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::array<std::uint8_t, OP_BYTES> payload{};
};

struct VrState {
  std::uint64_t view_number{0};
  std::uint64_t op_number{0};
  std::uint64_t commit_number{0};
  std::array<OpSlot, WINDOW> window{};                // primary
  std::array<ClientEntry, MAX_CLIENTS> client_table{};// primary
  std::array<ReorderEntry, REORDER_BUF> reorder_buf{};// backups
  std::vector<LogEntry> log;                          // every replica: the append-only log
  std::vector<std::uint64_t> applied;                 // every replica: the state machine
};

inline void open_op(std::span<OpSlot> window, std::uint64_t op, std::uint32_t client_id, std::uint32_t req_number) {
  OpSlot &s = window[op % WINDOW];
  s.op = op;
  s.client_id = client_id;
  s.req_number = req_number;
  s.vote_mask = 0;
  s.committed = false;
}

inline void record_vote(std::span<OpSlot> window, std::uint64_t op, unsigned backup_idx) {
  OpSlot &s = window[op % WINDOW];
  if (s.op == op) s.vote_mask |= (std::uint64_t{1} << backup_idx);
}

// Advances the commit point over consecutive ops holding at least min_votes.
inline std::uint64_t advance_commit(std::span<OpSlot> window, std::uint64_t commit_number, std::uint64_t op_number, unsigned min_votes) {
  while (commit_number < op_number) {
    OpSlot &s = window[(commit_number + 1) % WINDOW];
    if (s.op != commit_number + 1) break;
    if (static_cast<unsigned>(__builtin_popcountll(s.vote_mask)) < min_votes) break;
    s.committed = true;
    ++commit_number;
  }
  return commit_number;
}

inline DedupAction dedup_action(std::span<const ClientEntry> ct, std::uint32_t client_id, std::uint32_t req_number) {
  const ClientEntry &e = ct[client_id];
  if (req_number > e.last_req_number) return DedupAction::NEW;
  if (req_number < e.last_req_number) return DedupAction::STALE;
  return e.committed ? DedupAction::COMMITTED_REPLAY : DedupAction::IN_FLIGHT_REPLAY;
}

inline void open_client_op(std::span<ClientEntry> ct, std::uint32_t client_id, std::uint32_t req_number, std::uint64_t op_number) {
  ClientEntry &e = ct[client_id];
  e.last_req_number = req_number;
  e.op_number = op_number;
  e.committed = false;
  std::memset(e.cached_reply, 0, OP_BYTES);
}

inline void commit_client_reply(std::span<ClientEntry> ct, std::uint32_t client_id, std::uint64_t op_number, const std::uint8_t reply_bytes[OP_BYTES]) {
  ClientEntry &e = ct[client_id];
  if (e.op_number != op_number) return;
  std::memcpy(e.cached_reply, reply_bytes, OP_BYTES);
  e.committed = true;
}

inline void reorder_buffer_insert(std::span<ReorderEntry> buf, const VrMessage &m) {
  if (m.op_number == 0) return;
  ReorderEntry &slot = buf[m.op_number % REORDER_BUF];
  if (slot.op_number != 0 && slot.op_number != m.op_number) return;
  slot.op_number = m.op_number;
  slot.client_id = m.client_id;
  slot.req_number = m.req_number;
  slot.commit_number = m.commit_number;
  slot.view = m.view;
  std::memcpy(slot.op, m.op, OP_BYTES);
}

inline std::optional<ReorderEntry> reorder_buffer_take(std::span<ReorderEntry> buf, std::uint64_t op_number) {
  ReorderEntry &slot = buf[op_number % REORDER_BUF];
  if (slot.op_number != op_number) return std::nullopt;
  ReorderEntry out = slot;
  slot.op_number = 0;
  return out;
}

// Single-file example: role dispatch lives in main by design.
// NOLINTNEXTLINE(readability-function-size)
int main(int argc, char **argv) {
  const vrh::Args a = vrh::parse_args(argc, argv, MAX_CLIENTS, MAX_BACKUPS);
  const std::string primary_name = a.peers[0].first;
  const auto min_votes = static_cast<unsigned>((a.replicas - 1) / 2);// = f

  Commpass instance = Commpass::init(a.iface, a.peers, vrh::options(a));
  auto &backend = instance.backend();
  auto &cluster = instance.cluster();
  const std::string me = instance.local_system().name();
  const std::size_t my_index = vrh::my_index(instance, a.peers);
  std::cout << me << ": protocol " << net::to_string(instance.protocol()) << '\n';

  // ---------------- CLIENT NODES (peers[replicas..]) ----------------
  if (my_index >= a.replicas) {
    const auto client_node = static_cast<std::uint32_t>(my_index - a.replicas);
    const std::uint32_t id_base = client_node * a.load;// this node's logical client ids
    const RemoteSystem &primary = cluster.remote(primary_name);
    std::vector<double> rtts;
    rtts.reserve(a.requests);
    // `load` logical clients, each with one outstanding request.
    std::vector<VrMessage> in_flight(a.load);
    std::vector<char> in_flight_alive(a.load, 0);
    std::vector<std::chrono::steady_clock::time_point> send_ts(a.load);
    std::vector<std::uint32_t> next_req(a.load, 1);
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> issued{0};
    const auto retransmit_to = std::chrono::milliseconds(a.retransmit_ms);
    std::thread watchdog = vrh::watchdog(completed, a.requests);

    auto issue_new = [&](std::uint32_t c) {
      VrMessage &m = in_flight[c];
      m = {};
      m.type = MsgType::REQ;
      m.client_id = id_base + c;
      m.req_number = next_req[c]++;
      send_ts[c] = std::chrono::steady_clock::now();
      in_flight_alive[c] = 1;
      backend.send(primary, m);
      issued.fetch_add(1, std::memory_order_relaxed);
    };
    auto resend = [&](std::uint32_t c) {
      send_ts[c] = std::chrono::steady_clock::now();
      backend.send(primary, in_flight[c]);
    };

    sleep(2);// let the replicas reach their run() loops
    const auto t0 = std::chrono::steady_clock::now();
    const auto initial = static_cast<std::uint32_t>(std::min<std::uint64_t>(a.load, a.requests));
    for (std::uint32_t c = 0; c < initial; ++c) issue_new(c);

    while (completed.load(std::memory_order_relaxed) < a.requests) {
      backend.receive_no_copy(
          [&](Message<> &msg) {
            const VrMessage &r = msg.get<VrMessage>();
            if (r.type != MsgType::REPLY) return;
            if (r.client_id < id_base || r.client_id >= id_base + a.load) return;
            const std::uint32_t c = r.client_id - id_base;
            if (r.req_number != in_flight[c].req_number || in_flight_alive[c] == 0) return;
            const auto now = std::chrono::steady_clock::now();
            rtts.push_back(std::chrono::duration<double, std::micro>(now - send_ts[c]).count());
            completed.fetch_add(1, std::memory_order_relaxed);
            in_flight_alive[c] = 0;
            if (issued.load(std::memory_order_relaxed) < a.requests) issue_new(c);
          },
          std::chrono::milliseconds(1));
      const auto now = std::chrono::steady_clock::now();
      for (std::uint32_t c = 0; c < a.load; ++c) {
        if (in_flight_alive[c] != 0 && now - send_ts[c] > retransmit_to) resend(c);
      }
    }
    const auto t_end = std::chrono::steady_clock::now();
    watchdog.join();
    vrh::print_result(instance.protocol(), a, client_node, std::chrono::duration<double>(t_end - t0).count(), rtts);
    return 0;
  }

  // ---------------- REPLICAS ----------------
  auto state = std::make_shared<VrState>();

  if (me == primary_name) {
    // PREPAREs and COMMITs go to the backups only: the cluster also holds the
    // client nodes. Backups are recognised by IP.
    std::vector<std::uint32_t> backup_ips;
    for (std::size_t i = 1; i < a.replicas; ++i) backup_ips.push_back(net::IpAddress(a.peers[i].second).get_network_u32());
    auto is_backup = [backup_ips](const RemoteSystem &r) {
      return std::ranges::find(backup_ips, r.interface().default_ip().get_network_u32()) != backup_ips.end();
    };
    auto to_backups = [&](VrMessage &m) {
      for (const RemoteSystem &r : cluster.remotes())
        if (is_backup(r)) backend.send(r, m);
    };

    // REQ: dedup against the client table, then open the op and PREPARE it.
    instance.receive<VrMessage>(
        [](const RemoteSystem &, const VrMessage &m) { return m.type == MsgType::REQ; },
        [state, &backend, to_backups](const RemoteSystem &from, VrMessage &m) {
          if (m.client_id >= MAX_CLIENTS) return;
          state->client_table[m.client_id].client_ip = from.interface().default_ip().get_network_u32();
          switch (dedup_action(state->client_table, m.client_id, m.req_number)) {
            case DedupAction::STALE:
              return;
            case DedupAction::COMMITTED_REPLAY: {
              const ClientEntry &e = state->client_table[m.client_id];
              VrMessage rep{};
              rep.type = MsgType::REPLY;
              rep.view = state->view_number;
              rep.op_number = e.op_number;
              rep.commit_number = state->commit_number;
              rep.client_id = m.client_id;
              rep.req_number = m.req_number;
              std::memcpy(rep.op, e.cached_reply, OP_BYTES);
              backend.send(from, rep);
              return;
            }
            case DedupAction::IN_FLIGHT_REPLAY: {
              const ClientEntry &e = state->client_table[m.client_id];
              VrMessage p{};
              p.type = MsgType::PREPARE;
              p.view = state->view_number;
              p.op_number = e.op_number;// the same op, prepared again
              p.commit_number = state->commit_number;
              p.client_id = m.client_id;
              p.req_number = m.req_number;
              std::memcpy(p.op, m.op, OP_BYTES);
              to_backups(p);
              return;
            }
            case DedupAction::NEW: {
              const std::uint64_t op = ++state->op_number;
              open_op(state->window, op, m.client_id, m.req_number);
              open_client_op(state->client_table, m.client_id, m.req_number, op);
              LogEntry e{op, m.client_id, m.req_number, {}};
              std::memcpy(e.payload.data(), m.op, OP_BYTES);
              state->log.push_back(e);
              VrMessage p = m;
              p.type = MsgType::PREPARE;
              p.view = state->view_number;
              p.op_number = op;
              p.commit_number = state->commit_number;
              to_backups(p);
              return;
            }
          }
        });

    // PREPARE_OK: record the vote, advance the commit point, COMMIT, REPLY.
    instance.receive<VrMessage>(
        [](const RemoteSystem &, const VrMessage &m) { return m.type == MsgType::PREPARE_OK; },
        [state, &backend, &cluster, min_votes, to_backups](const RemoteSystem &from, VrMessage &m) {
          const std::size_t vote_bit = cluster.position_of(from);
          if (vote_bit >= MAX_BACKUPS) return;
          record_vote(state->window, m.op_number, static_cast<unsigned>(vote_bit));
          const std::uint64_t before = state->commit_number;
          state->commit_number = advance_commit(state->window, state->commit_number, state->op_number, min_votes);
          if (state->commit_number == before) return;
          VrMessage cm{};
          cm.type = MsgType::COMMIT;
          cm.view = state->view_number;
          cm.op_number = state->commit_number;
          cm.commit_number = state->commit_number;
          to_backups(cm);
          for (std::uint64_t op = before + 1; op <= state->commit_number; ++op) {
            const OpSlot &s = state->window[op % WINDOW];
            state->applied.push_back(op);// execute
            const ClientEntry &ce = state->client_table[s.client_id];
            if (ce.client_ip == 0) continue;
            const RemoteSystem &client = cluster.remote(net::IpAddress::from_network_u32(ce.client_ip));
            VrMessage rep{};
            rep.type = MsgType::REPLY;
            rep.view = state->view_number;
            rep.op_number = op;
            rep.commit_number = state->commit_number;
            rep.client_id = s.client_id;
            rep.req_number = s.req_number;
            commit_client_reply(state->client_table, s.client_id, op, rep.op);
            backend.send(client, rep);
          }
        });

    instance.run();
    return 0;
  }

  // ---------------- BACKUPS ----------------
  auto log_append = [state](std::uint64_t op, std::uint32_t cid, std::uint32_t req, const std::uint8_t *payload) {
    LogEntry e{op, cid, req, {}};
    std::memcpy(e.payload.data(), payload, OP_BYTES);
    state->log.push_back(e);
  };
  auto apply_committed = [state] {// execute every committed, accepted op
    const std::uint64_t target = std::min(state->commit_number, state->op_number);
    while (state->applied.size() < target) state->applied.push_back(state->applied.size() + 1);
  };

  // PREPARE: log, ack, execute what is committed; buffer out-of-order ops.
  instance.receive<VrMessage>(
      [](const RemoteSystem &, const VrMessage &m) { return m.type == MsgType::PREPARE; },
      [state, &backend, log_append, apply_committed](const RemoteSystem &from, VrMessage &m) {
        state->commit_number = std::max(state->commit_number, m.commit_number);
        apply_committed();
        const std::uint64_t op = m.op_number;
        auto send_ok = [&](std::uint64_t ack_op, std::uint64_t ack_view) {
          VrMessage ok{};
          ok.type = MsgType::PREPARE_OK;
          ok.view = ack_view;
          ok.op_number = ack_op;
          backend.send(from, ok);
        };
        if (op <= state->op_number) {// duplicate: re-ack
          send_ok(op, state->view_number);
          return;
        }
        if (op != state->op_number + 1) {// gap: buffer, no ack yet
          reorder_buffer_insert(state->reorder_buf, m);
          return;
        }
        state->op_number = op;
        log_append(op, m.client_id, m.req_number, m.op);
        send_ok(op, state->view_number);
        while (auto e = reorder_buffer_take(state->reorder_buf, state->op_number + 1)) {
          state->commit_number = std::max(state->commit_number, e->commit_number);
          state->op_number = e->op_number;
          log_append(e->op_number, e->client_id, e->req_number, e->op);
          send_ok(e->op_number, e->view);
        }
        apply_committed();
      });

  // COMMIT: advance the commit point and execute.
  instance.receive<VrMessage>(
      [](const RemoteSystem &, const VrMessage &m) { return m.type == MsgType::COMMIT; },
      [state, apply_committed](const RemoteSystem &, VrMessage &m) {
        state->commit_number = std::max(state->commit_number, m.commit_number);
        apply_committed();
      });

  instance.run();
  return 0;
}
