#pragma once

#include "backends/backend.h"
#include "commpass.h"
#include "utils/logger.h"
#include "vr_core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

/*
 * VR's replica and client node on the paper's routines. One `Replica` takes its role from the view. As the primary
 * it acts through the REQ routine and the keyed PREPARE_OK quorum; as a backup through the acks and the view timer.
 * The timer's expiry starts the view change: START_VIEW_CHANGE goes to every other replica, and the keyed quorums
 * (key = view) elect the primary of view + 1. The logs are merged by the VR rule and every replica installs the
 * START_VIEW. The `ClientNode` rotates its retransmission over the replicas and learns the primary from a reply's
 * view. Header-only so a test runs three replicas and a client in one process (`vr_view_change_test.cpp`). `vr.cpp`
 * parses the command line and gives each node its role from its position.
 */

namespace vr {

/** A step of the client's loop returns at the latest after this, so the retransmit scan runs at least that often. */
inline constexpr auto CLIENT_POLL = std::chrono::milliseconds(1);

/** The client's watchdog: a run not complete after this long is taken for a stalled closed loop, a bug and not a slow
 * run. A deeply overloaded run retransmits many times and still completes within it. */
inline constexpr auto WATCHDOG_BUDGET = std::chrono::seconds(600);

/** How often the watchdog checks whether the run completed. */
inline constexpr auto WATCHDOG_POLL = std::chrono::milliseconds(200);

/** The share of a client's samples dropped as warm-up before the percentiles. */
inline constexpr double WARMUP_FRACTION = 0.1;

/** The command line, parsed and checked (`vr.cpp`'s parse), plus the knobs a test sets. */
struct Config {
  Flags flags;
  std::string iface;
  std::optional<commpass::backends::Kind> backend;
  commpass::Commpass::RemoteNodesList peers;
  std::uint64_t requests{0};
  std::uint32_t load{0};
  std::uint32_t retransmit_ms{0};
  std::size_t replicas{0};
  std::uint32_t n_clients{0};
  unsigned min_votes{0};  ///< f: the votes of other replicas that make a quorum.

  /** A backup's silence bound before it suspects the primary (`--view-timeout-ms`; the test's 200 ms). */
  std::chrono::milliseconds view_timeout{VIEW_CHANGE_TIMEOUT};

  /** How long a client waits before its first request, so the replicas reach their loops (the test's 0). */
  std::chrono::seconds settle{2};

  /** Whether the client runs its watchdog thread (the test's false). */
  bool watchdog{true};
};

/**
 * One real log entry: the op payload deep-copied, the way Electrode's Log::Append stores a request. The entry is a
 * flat POD with no protobuf and no hash per entry: Electrode disables hashing for VR too.
 */
struct RealLogEntry {
  std::uint64_t op{0};
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::array<std::uint8_t, OP_BYTES> payload{};
};

/**
 * A replica's state, held on the plain heap (`std::make_shared`). VR uses only user-space routines, so the state
 * needs no eBPF-map backing and is not made by `create_state`.
 */
struct VrState {
  ViewState view;
  std::uint64_t op_number{0};
  std::uint64_t commit_number{0};
  std::array<OpSlot, WINDOW> window{};  ///< The primary's rounds; filled from the merged tail at a view change.

  /** Kept by every replica (the backups from the PREPAREs they accept), so a new primary dedups. */
  std::array<ClientEntry, MAX_CLIENTS> client_table{};
  std::array<ReorderEntry, REORDER_BUFFER_SLOTS> reorder_buffer{};  ///< Used by a backup only.

  /** The top of the real log's unbroken prefix `1 .. log_contiguous`. The apply reads it and scans nothing. */
  std::uint64_t log_contiguous{0};

  /** The real log, in op order: the primary's with --log, the backups' with --execute-replicas. It grows with the
   * run, and a view change drops what a replica held above the merged top. */
  std::vector<RealLogEntry> log;
  std::vector<std::uint64_t> applied;  ///< The state-machine apply target, same owners.
  UncommittedLog uncommitted;          ///< The ops since the last commit: what a view change carries.

  // The view change in progress: the view it is for, the headers the new primary heard, the tails collected.
  // `merge_pending` says the DO_VIEW_CHANGE quorum fired and the merge waits for the chosen tail.
  std::uint64_t pending_view{0};
  std::uint64_t announced_view{0};  ///< The last view this replica sent START_VIEW_CHANGE for.
  std::vector<DoViewChange> heard;
  TailCollector tails;
  bool merge_pending{false};
  std::optional<std::uint64_t> installing_view;  ///< A START_VIEW whose tail is still arriving.
  std::uint64_t installing_op{0};
  std::uint64_t installing_commit{0};
};

/**
 * A replica of Viewstamped Replication.
 *
 * The normal case:
 * - The primary of the view dispatches a REQ over the dedup state: new, stale, a replay in flight, a committed replay.
 * - It sends its PREPARE to the backups as one multicast over a group or as the send loop (`vr::primary_multicasts`).
 * - It tallies the PREPARE_OKs through the library's keyed quorum, one round per op number.
 * - A backup acknowledges a PREPARE of its view through `ack` (the next op, a duplicate) and holds one ahead of a gap.
 * - A backup keeps the view timer, which the primary's messages re-arm.
 *
 * The view change, started by the timer's expiry:
 * - The suspicion goes to every other replica as START_VIEW_CHANGE for view + 1.
 * - The keyed quorum of f other suspicions sends DO_VIEW_CHANGE to the primary of view + 1: the header, then one
 *   message per uncommitted op.
 * - The keyed quorum of f DO_VIEW_CHANGEs at that primary merges the logs by the VR rule: the largest last normal
 *   view, then the largest op.
 * - That primary sends START_VIEW to the others (the header, then the merged tail) and every replica installs it.
 *
 * A routine's condition drops a message of a view the replica has left. Every node is addressed by its position.
 */
class Replica {
 public:
  /** Replica `index` of the peer list's first `replicas` (view 0's primary is 0). Every replica's position is resolved
   * from the cluster. */
  Replica(commpass::Commpass &instance, const Config &config, std::size_t index)
      : m_instance(instance), m_backend(instance.backend()), m_config(config), m_index(index),
        m_state(std::make_shared<VrState>()),
        // RDMA's hardware group and UDP's joined group reach their members alone; a broadcast frame reaches every
        // node.
        m_multicast_is_a_group(instance.backend().multicast() != nullptr
                               && instance.backend().multicast()->is_group()) {
    m_replicas.reserve(config.replicas);
    for (std::size_t i = 0; i < config.replicas; ++i) {
      const commpass::net::Position position = instance.cluster().position(config.peers[i].first);
      m_replicas.push_back(position);
      m_index_of[position.value] = i;
    }
  }

  /** Register everything, once, in the order the frames must meet it: the primary's routines, the backups', the
   * timers, then the routines of the view change and of the state transfer. */
  void start() {
    register_primary_routines();
    register_backup_routines();
    start_timers();
    register_start_view_change_routines();
    register_do_view_change_routines();
    register_start_view_routines();
    register_state_transfer_routines();
  }

  /** Register everything, then run the loop until the process is stopped. */
  int run() {
    start();
    m_instance.run();
    return 0;
  }

  /** The view this replica is in. */
  [[nodiscard]] std::uint64_t view() const noexcept { return m_state->view.view; }

  /** Serving its view, or between views. */
  [[nodiscard]] Status status() const noexcept { return m_state->view.status; }

  /** Whether this replica leads its view and serves it (a leader between views is not the primary yet). */
  [[nodiscard]] bool is_primary() const noexcept {
    return m_state->view.status == Status::NORMAL && primary_of(m_state->view.view, m_config.replicas) == m_index;
  }

  /** The last op this replica opened or accepted. */
  [[nodiscard]] std::uint64_t op_number() const noexcept { return m_state->op_number; }

  /** The commit point this replica knows. */
  [[nodiscard]] std::uint64_t commit_number() const noexcept { return m_state->commit_number; }

  /** How many ops the real log holds (--execute-replicas / --log). */
  [[nodiscard]] std::size_t logged() const noexcept { return m_state->log.size(); }

  /** How many ops were applied to the state machine (--execute-replicas / --log). */
  [[nodiscard]] std::size_t applied_count() const noexcept { return m_state->applied.size(); }

  /** The view this replica is changing to while its status is VIEW_CHANGE (its view otherwise): for tests and
   * diagnosis. */
  [[nodiscard]] std::uint64_t pending_view() const noexcept {
    return m_state->view.status == Status::VIEW_CHANGE ? m_state->pending_view : m_state->view.view;
  }

  /** The replicas whose DO_VIEW_CHANGE header this replica holds for the pending view (its own among them when it leads
   * it): for tests and diagnosis. */
  [[nodiscard]] std::vector<std::size_t> merge_candidates() const {
    std::vector<std::size_t> out;
    for (const DoViewChange &heard : m_state->heard) {
      out.push_back(heard.replica);
    }
    return out;
  }

 private:
  /** The view-change quorums' rounds: the views in flight at once (a keyed table of this size). */
  static constexpr std::size_t VIEW_ROUNDS = 16;

  /** The primary's heartbeat period is the view timeout over this, so a backup sees several before it suspects. */
  static constexpr int HEARTBEAT_DIVISOR = 4;

  /** A missing entry is asked for again after the view timeout over this. */
  static constexpr int REFETCH_DIVISOR = 4;

  /** A peer's position, as the routines take it. */
  using Position = commpass::net::Position;

  // --- the registrations, in the order `start()` makes them ---

  /**
   * Register the primary's routines: the REQ dispatch and the keyed quorum over the PREPARE_OKs. The quorum takes f
   * distinct backups per op number, with the window as the rounds.
   */
  void register_primary_routines() {
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) { return message.type == MsgType::REQ && is_primary(); },
        [this](Position from, VrMessage &request) { on_request(from, request); });

    m_instance.quorum<VrMessage>(
        m_config.min_votes,
        // The view above the op: an op number issued again after a change meets no stale votes.
        [](const VrMessage &message) { return prepare_ok_key(message.view, message.op_number); },
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::PREPARE_OK && message.view == m_state->view.view && is_primary();
        },
        [this](Position, VrMessage &prepare_ok) { on_quorum(prepare_ok.op_number); }, WINDOW);
  }

  /**
   * Register the backups' routines: the two acks, the receive of a PREPARE ahead of a gap, and the receive of a
   * COMMIT. The first three are disjoint by `prepare_kind` on arrival. After `accept()` in the first ack advanced
   * `op_number`, the same frame would read as a duplicate. That ack's update rewrote the type to PREPARE_OK first, so
   * the second ack's condition does not see a PREPARE.
   */
  void register_backup_routines() {
    // The expected next op is accepted and acknowledged.
    m_instance.ack<VrMessage>(
        [this](Position, const VrMessage &message) {
          return is_prepare_of_my_view(message)
              && prepare_kind(message.op_number, m_state->op_number) == PrepareKind::NEXT;
        },
        [this](Position from, VrMessage &prepare) {
          accept(from, prepare);
          turn_into_ok(prepare);
        });

    // A duplicate is acknowledged again.
    m_instance.ack<VrMessage>(
        [this](Position, const VrMessage &message) {
          return is_prepare_of_my_view(message)
              && prepare_kind(message.op_number, m_state->op_number) == PrepareKind::DUPLICATE;
        },
        [this](Position, VrMessage &prepare) {
          on_primary_heard(prepare);
          turn_into_ok(prepare);
        });

    // An op ahead of a gap is held in the reorder buffer and gets no answer yet.
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return is_prepare_of_my_view(message)
              && prepare_kind(message.op_number, m_state->op_number) == PrepareKind::GAP;
        },
        [this](Position, VrMessage &prepare) {
          on_primary_heard(prepare);
          reorder_buffer_insert(m_state->reorder_buffer, prepare);
        });

    // A COMMIT advances the commit point and re-arms the view timer. It is the explicit one the primary sends under
    // its flag, or the heartbeat an idle primary sends so its backups do not suspect it.
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          // A changing replica still carries the old view's number. Without the status guard, the old primary's COMMIT
          // would move its commit point and re-arm its view timer. The guard keeps the change going.
          return message.type == MsgType::COMMIT && message.view == m_state->view.view
              && m_state->view.status == Status::NORMAL && !is_primary();
        },
        [this](Position, VrMessage &commit) { on_primary_heard(commit); });
  }

  /**
   * Start the two timers. The view timer runs from the start on a backup, so a primary dead before its first PREPARE
   * is replaced too. A live primary keeps its own view timer stopped, and its heartbeat keeps the backups' timers from
   * expiring.
   */
  void start_timers() {
    m_timer =
        m_instance.timeout(m_config.view_timeout, commpass::async::Policy::LOW_POWER, [this] { on_primary_silent(); });
    if (is_primary()) {
      m_timer.stop();
    }

    // The primary's heartbeat: a COMMIT when nothing went to the backups for a quarter of the view timeout. The
    // critical path pays one flag store per send. Under the closed-loop benchmark a tick finds the flag set and sends
    // nothing.
    (void) m_instance.cron(m_config.view_timeout / HEARTBEAT_DIVISOR, commpass::async::Policy::LOW_POWER,
                           [this] { heartbeat(); });
  }

  /**
   * Register the START_VIEW_CHANGE routines. A START_VIEW_CHANGE for a greater view is joined on sight: the replica
   * sends its own for that view. A frame of its own (a UDP group's loopback) is no vote. The frame is then tallied:
   * the f-th distinct other sender fires the DO_VIEW_CHANGE to the new primary.
   */
  void register_start_view_change_routines() {
    m_instance.receive<VrMessage>(
        [this](Position from, const VrMessage &message) {
          return message.type == MsgType::START_VIEW_CHANGE && message.view > m_state->view.view
              && index_of(from) != m_index;
        },
        [this](Position, VrMessage &message) { start_view_change(message.view); });

    m_instance.quorum<VrMessage>(
        m_config.min_votes, [](const VrMessage &message) { return message.view; },
        [this](Position from, const VrMessage &message) {
          return message.type == MsgType::START_VIEW_CHANGE && message.view > m_state->view.view
              && index_of(from) != m_index;
        },
        [this](Position, VrMessage &message) { on_start_view_change_quorum(message.view); }, VIEW_ROUNDS);
  }

  /**
   * Register the DO_VIEW_CHANGE routines. The new primary records every header on sight, because the quorum delivers
   * only the f-th. The f-th distinct sender then fires the merge; the tails' ops arrive after their headers.
   */
  void register_do_view_change_routines() {
    // Every header is recorded.
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::DO_VIEW_CHANGE && leads_pending(message.view);
        },
        [this](Position from, VrMessage &message) { on_do_view_change(from, message); });

    // The f-th header from another replica lets the merge run.
    m_instance.quorum<VrMessage>(
        m_config.min_votes, [](const VrMessage &message) { return message.view; },
        [this](Position from, const VrMessage &message) {
          return message.type == MsgType::DO_VIEW_CHANGE && leads_pending(message.view) && index_of(from) != m_index;
        },
        [this](Position, VrMessage &message) {
          if (message.view != m_state->pending_view) {
            return;  // a late quorum of an earlier view this replica also leads: not the pending view's
          }
          m_state->merge_pending = true;
          try_merge();
        },
        VIEW_ROUNDS);

    // An op of a sender's tail goes to that sender's collection.
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::DO_VIEW_CHANGE_OP && leads_pending(message.view);
        },
        [this](Position from, VrMessage &message) {
          (void) m_state->tails.offer(index_of(from), message);
          try_merge();
        });
  }

  /**
   * Register the START_VIEW routines, through which the backups install the new primary's view: the header opens the
   * merged tail's collection, the ops fill it.
   */
  void register_start_view_routines() {
    m_instance.receive<VrMessage>(
        [this](Position from, const VrMessage &message) {
          return message.type == MsgType::START_VIEW && message.view >= start_view_floor() && index_of(from) != m_index;
        },
        [this](Position from, VrMessage &message) { on_start_view(from, message); });

    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::START_VIEW_OP && m_state->installing_view.has_value()
              && message.view == *m_state->installing_view;
        },
        [this](Position from, VrMessage &message) {
          (void) m_state->tails.offer(index_of(from), message);
          try_install(from);
        });
  }

  /**
   * Register the state transfer's routines. A replica may install a view with its commit point behind the chosen
   * log's. It then misses the committed ops in between, because the tail starts at the chosen log's commit point. Under
   * --execute-replicas it asks the primary for the range and files the answers in order. The primary serves them from
   * its log, a window at most per request.
   */
  void register_state_transfer_routines() {
    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::GET_STATE && message.view == m_state->view.view
              && m_state->view.status == Status::NORMAL;
        },
        [this](Position from, VrMessage &message) { on_get_state(from, message); });

    m_instance.receive<VrMessage>(
        [this](Position, const VrMessage &message) {
          return message.type == MsgType::NEW_STATE_OP && message.view == m_state->view.view
              && m_state->view.status == Status::NORMAL && backups_log_and_execute(m_config.flags);
        },
        [this](Position, VrMessage &message) { on_new_state(message); });
  }

  // --- what the routines share: the conditions, the heartbeat, the send to the replicas ---

  /** A sender's replica index, by its position; a client's position maps to `replicas`. */
  [[nodiscard]] std::size_t index_of(commpass::net::Position from) const {
    const auto found = m_index_of.find(from.value);
    return found == m_index_of.end() ? m_config.replicas : found->second;
  }

  /** Whether this replica leads `view` and has not installed it: `view` is above the view it is in. It is the
   * condition of the DO_VIEW_CHANGE routines. */
  [[nodiscard]] bool leads_pending(std::uint64_t view) const noexcept {
    return view > m_state->view.view && primary_of(view, m_config.replicas) == m_index;
  }

  /** The lowest view a START_VIEW may install here: the view this replica is changing to, or the next one after the
   * view it serves (it never goes back). */
  [[nodiscard]] std::uint64_t start_view_floor() const noexcept {
    return m_state->view.status == Status::VIEW_CHANGE ? m_state->pending_view : m_state->view.view + 1;
  }

  /** A PREPARE the paper's "latest view" rule lets this backup consider: its own view, while it is a backup in the
   * normal status. */
  [[nodiscard]] bool is_prepare_of_my_view(const VrMessage &message) const {
    return message.type == MsgType::PREPARE && acceptable_view(message.view, m_state->view.view)
        && m_state->view.status == Status::NORMAL && !is_primary();
  }

  /** Turn the acknowledged PREPARE into the PREPARE_OK the routine sends back to the primary: the ack's update. Its
   * view and op number stay as they are. */
  static void turn_into_ok(VrMessage &message) { message.type = MsgType::PREPARE_OK; }

  /** Run the heartbeat's tick: send a COMMIT of the commit point to the backups when this primary sent nothing since
   * the last tick. A lagging primary's re-ask for its hole rides on it. */
  void heartbeat() {
    maybe_refetch();
    if (is_primary() && !m_sent_since_tick) {
      VrMessage commit = commit_message(m_state->view.view, m_state->commit_number);
      send_to_replicas(commit);
    }
    m_sent_since_tick = false;
  }

  /** Send one message to every other replica: as a multicast (the paper's) or in a send loop, by the flags and the
   * backend (vr::primary_multicasts). */
  void send_to_replicas(VrMessage &message) {
    m_sent_since_tick = true;
    if (primary_multicasts(m_config.flags, m_multicast_is_a_group)) {
      m_backend.multicast(message);
      return;
    }

    for (std::size_t i = 0; i < m_replicas.size(); ++i) {
      if (i != m_index) {
        m_backend.send(m_replicas[i], message);
      }
    }
  }

  // --- the primary's normal case ---

  /** Handle a REQ: the four-case dispatch over the client's entry. */
  void on_request(commpass::net::Position from, const VrMessage &request) {
    if (request.client_id >= MAX_CLIENTS) {
      return;  // keeps every table index in range
    }

    // Remember this client's node in its entry. With several client nodes, the REPLY at commit time must go to the
    // node that issued the request.
    m_state->client_table[request.client_id].client = from.value;

    switch (dedup_action(m_state->client_table, request.client_id, request.req_number)) {
      case DedupAction::STALE: return;
      case DedupAction::COMMITTED_REPLAY: replay_committed(from, request); return;
      case DedupAction::IN_FLIGHT_REPLAY: replay_in_flight(request); return;
      case DedupAction::NEW: open_new(request); return;
    }
  }

  /** Send the cached REPLY of a committed op to the client again. */
  void replay_committed(commpass::net::Position from, const VrMessage &request) {
    const ClientEntry &entry = m_state->client_table[request.client_id];
    VrMessage reply = reply_message(m_state->view.view, entry.op_number, m_state->commit_number, request.client_id,
                                    request.req_number);
    std::memcpy(reply.op, entry.cached_reply, OP_BYTES);
    m_backend.send(from, reply);
  }

  /** Send the PREPARE of an op still in flight to the backups again. */
  void replay_in_flight(const VrMessage &request) {
    const ClientEntry &entry = m_state->client_table[request.client_id];
    // The op number is the entry's: the same op again, not the next one.
    VrMessage prepare = prepare_message(m_state->view.view, entry.op_number, m_state->commit_number, request.client_id,
                                        request.req_number, request.op);
    send_to_replicas(prepare);
  }

  /** Open a new request: take the next op, fill its window slot, client entry and uncommitted entry, append to the log
   * under --log, and send the PREPARE to the backups. */
  void open_new(const VrMessage &request) {
    const std::uint64_t op_number = ++m_state->op_number;
    open_op(m_state->window, op_number, request.client_id, request.req_number);
    open_client_op(m_state->client_table, request.client_id, request.req_number, op_number);
    remember_uncommitted(op_number, request.client_id, request.req_number, m_state->view.view, request.op);

    if (primary_logs(m_config.flags)) {
      // --log: real log append, the op payload deep-copied into the growing log.
      RealLogEntry entry{op_number, request.client_id, request.req_number, {}};
      std::memcpy(entry.payload.data(), request.op, OP_BYTES);
      m_state->log.push_back(entry);

      // The op extends the unbroken prefix when the log holds every op below it. A primary that a change makes a
      // backup applies from that mark, so its own appends must move it as `log_insert` does.
      if (m_state->log_contiguous + 1 == op_number) {
        m_state->log_contiguous = op_number;
      }
    }

    VrMessage prepare = request;
    prepare.type = MsgType::PREPARE;
    prepare.view = m_state->view.view;
    prepare.op_number = op_number;
    prepare.commit_number = m_state->commit_number;
    send_to_replicas(prepare);
  }

  /** Handle the quorum of PREPARE_OKs for `op_number` (the library's keyed quorum fired): mark the slot quorate, run
   * the commit cascade, send the COMMIT under its flag, then the REPLYs. */
  void on_quorum(std::uint64_t op_number) {
    if (!mark_quorate(m_state->window, op_number)) {
      return;  // a round of an op the window no longer holds
    }

    const std::uint64_t before = m_state->commit_number;
    m_state->commit_number = advance_commit(m_state->window, m_state->commit_number, m_state->op_number);
    if (m_state->commit_number == before) {
      return;
    }

    if (primary_broadcasts_commit(m_config.flags)) {
      // --commit-broadcast: tell every backup the new commit point explicitly, as Electrode does with
      // SendMessageToAll(Commit). This is on the primary's critical path: one multicast, or 2f sends. It is the flag
      // that costs throughput, mostly on UDP.
      VrMessage commit = commit_message(m_state->view.view, m_state->commit_number);
      send_to_replicas(commit);
    }

    for (std::uint64_t committed = before + 1; committed <= m_state->commit_number; ++committed) {
      reply_committed(committed);
    }
    m_state->uncommitted.trim(m_state->commit_number);
  }

  /** Send the REPLY of a newly committed op to the node that issued its request. Under --log the op is applied to the
   * state machine first. */
  void reply_committed(std::uint64_t op_number) {
    const OpSlot &slot = m_state->window[op_number % WINDOW];
    if (primary_logs(m_config.flags)) {
      m_state->applied.push_back(op_number);  // --log: the "execute", the committed op applied to the state machine
    }

    // Route the REPLY to the node that issued this op's request: the REQ handler bounds client_id and records the
    // node's position per entry. An op inherited by a view change has none, and its client's retransmission finds
    // the committed reply.
    const ClientEntry &entry = m_state->client_table[slot.client_id];
    const commpass::net::Position client{entry.client};
    VrMessage reply =
        reply_message(m_state->view.view, op_number, m_state->commit_number, slot.client_id, slot.req_number);
    commit_client_reply(m_state->client_table, slot.client_id, op_number, reply.op);
    if (client.known()) {
      m_backend.send(client, reply);
    }
  }

  // --- the backups' normal case ---

  /** Note that the primary was heard: its PREPARE or COMMIT arrived, so it is alive. Re-arm the view timer, raise the
   * commit point to the message's and apply the committed ops. */
  void on_primary_heard(const VrMessage &message) {
    m_timer.reset();
    const std::uint64_t before = m_state->commit_number;
    m_state->commit_number = std::max(m_state->commit_number, message.commit_number);
    if (m_state->commit_number != before) {
      commit_client_entries(before + 1, m_state->commit_number);
      m_state->uncommitted.trim(m_state->commit_number);
    }
    apply_committed();
  }

  /** Append the accepted op to this backup's real log under --execute-replicas. A no-op otherwise. */
  void log_append(std::uint64_t op_number, std::uint32_t client_id, std::uint32_t req_number,
                  const std::uint8_t *payload) {
    if (!backups_log_and_execute(m_config.flags)) {
      return;
    }
    RealLogEntry entry{op_number, client_id, req_number, {}};
    std::memcpy(entry.payload.data(), payload, OP_BYTES);
    log_insert(entry);
  }

  /**
   * Insert `entry` into the real log, in op order and once. It is the way in for an accepted op, a view change's tail
   * and a state transfer. The primary's `open_new` appends to the log directly and moves the top of the unbroken
   * prefix itself. A START_VIEW's tail carries ops a replica may have accepted already (the new primary its own, a
   * backup those it acknowledged). Appended blindly, they would double the log at every change. The top of the
   * unbroken prefix advances over what the entry joins, so the apply never scans.
   */
  void log_insert(const RealLogEntry &entry) {
    auto place = std::ranges::lower_bound(m_state->log, entry.op, {}, &RealLogEntry::op);
    if (place != m_state->log.end() && place->op == entry.op) {
      return;
    }

    place = m_state->log.insert(place, entry);
    while (place != m_state->log.end() && place->op == m_state->log_contiguous + 1) {
      m_state->log_contiguous = place->op;
      ++place;
    }
  }

  /** Apply every committed-and-accepted op into `applied` under --execute-replicas. The op numbers are consecutive, so
   * `applied.size()` is the last applied op. */
  void apply_committed() {
    if (!backups_log_and_execute(m_config.flags)) {
      return;
    }

    // Bounded by the log's contiguous top: an op the log does not hold is not applied. A merger whose commit
    // lagged fetches the hole first (on_new_state), then applies.
    const std::uint64_t target =
        std::min({m_state->commit_number, m_state->op_number, first_missing_op(m_state->commit_number) - 1});
    while (m_state->applied.size() < target) {
      m_state->applied.push_back(m_state->applied.size() + 1);
    }
    maybe_refetch();
  }

  /**
   * Apply the state transfer's progress rule. While a hole below the commit point bounds the apply, the range is asked
   * for again from the same replica, at most once per quarter of the view timeout. A lost GET_STATE or NEW_STATE_OP is
   * then recovered on the primary's next message or on the heartbeat's next tick. A hole that replica cannot fill is
   * asked for at that pace, never in a tight loop.
   */
  void maybe_refetch() {
    if (!backups_log_and_execute(m_config.flags) || !m_fetch_target.known()) {
      return;
    }

    const std::uint64_t missing = first_missing_op(m_state->commit_number);
    if (missing > m_state->commit_number) {
      return;
    }

    if (std::chrono::steady_clock::now() - m_fetch_asked_at >= m_config.view_timeout / REFETCH_DIVISOR) {
      request_state_from(m_fetch_target, missing, m_state->commit_number);
    }
  }

  /** The first op in `1 .. upto` the real log does not hold, or `upto + 1` when it holds them all. It is the top of
   * the unbroken prefix plus one, so no scan. */
  [[nodiscard]] std::uint64_t first_missing_op(std::uint64_t upto) const noexcept {
    return std::min(m_state->log_contiguous + 1, upto + 1);
  }

  /** Ask `target` for the committed ops `first .. last` this replica misses (the answers come as NEW_STATE_OPs). The
   * target and the time are kept for the re-ask. */
  void request_state_from(commpass::net::Position target, std::uint64_t first, std::uint64_t last) {
    if (first > last) {
      return;
    }
    VrMessage ask = get_state_message(m_state->view.view, first, last);
    m_fetch_target = target;
    m_fetch_asked_at = std::chrono::steady_clock::now();
    m_backend.send(target, ask);
  }

  /** Answer a GET_STATE: send the entries `op_number .. commit_number` this replica holds, a window at most, one frame
   * each. The primary answers as a rule; the chosen log's sender does when the new primary itself lagged. */
  void on_get_state(commpass::net::Position from, const VrMessage &ask) {
    const std::uint64_t last = std::min(ask.commit_number, ask.op_number + WINDOW - 1);
    for (const RealLogEntry &entry : m_state->log) {
      if (entry.op < ask.op_number) {
        continue;
      }
      if (entry.op > last) {
        break;
      }

      VrMessage message =
          new_state_op_message(m_state->view.view, entry.op, entry.client_id, entry.req_number, entry.payload.data());
      m_backend.send(from, message);
    }
  }

  /**
   * File a NEW_STATE_OP of the installed view, in op order, when it is committed and the log does not hold it. A
   * duplicate, an op above the commit point or one already held is dropped. The committed ops are then applied; a hole
   * that remains is asked for again by the progress rule, at its pace.
   */
  void on_new_state(const VrMessage &message) {
    if (message.op_number == 0 || message.op_number > m_state->commit_number) {
      return;
    }

    RealLogEntry entry{message.op_number, message.client_id, message.req_number, {}};
    std::memcpy(entry.payload.data(), message.op, OP_BYTES);
    log_insert(entry);
    apply_committed();  // the re-ask, when a hole remains, belongs to the progress rule (maybe_refetch)
  }

  /** Send the PREPARE_OK for `op_number` in `view` to the primary. It acknowledges a held op drained after an accepted
   * one; the routine acknowledges the accepted one itself. */
  void send_ok(commpass::net::Position primary, std::uint64_t op_number, std::uint64_t view) {
    VrMessage ack = prepare_ok_message(view, op_number);
    m_backend.send(primary, ack);
  }

  /** Accept the expected next PREPARE. The primary was heard (`on_primary_heard`); the op is accepted, remembered and
   * logged. The held consecutive ones are drained after it and acknowledged by hand. */
  void accept(commpass::net::Position from, const VrMessage &prepare) {
    on_primary_heard(prepare);
    accept_op(prepare.op_number, prepare.client_id, prepare.req_number, prepare.view, prepare.op);

    while (auto held = reorder_buffer_take(m_state->reorder_buffer, m_state->op_number + 1)) {
      m_state->commit_number = std::max(m_state->commit_number, held->commit_number);
      accept_op(held->op_number, held->client_id, held->req_number, held->view, held->op);
      send_ok(from, held->op_number, held->view);
    }
    apply_committed();  // newly accepted ops may already be committed
  }

  /** Record one accepted op: advance the op number and open the client's entry (a new primary dedups from it). Keep
   * the uncommitted entry and append to the real log under its flag. */
  void accept_op(std::uint64_t op_number, std::uint32_t client_id, std::uint32_t req_number, std::uint64_t view,
                 const std::uint8_t *payload) {
    m_state->op_number = op_number;
    if (client_id < MAX_CLIENTS) {
      open_client_op(m_state->client_table, client_id, req_number, op_number);
    }
    remember_uncommitted(op_number, client_id, req_number, view, payload);
    log_append(op_number, client_id, req_number, payload);
  }

  /** Keep an op's entry in the uncommitted log. The log is a window of WINDOW ops, so a refusal is an op too far ahead
   * of the commit point. Each refusal is logged, because a stall that long is news in itself. */
  void remember_uncommitted(std::uint64_t op_number, std::uint32_t client_id, std::uint32_t req_number,
                            std::uint64_t view, const std::uint8_t *payload) {
    LogEntry entry{.op_number = op_number, .client_id = client_id, .req_number = req_number, .view = view};
    std::memcpy(entry.op, payload, OP_BYTES);
    if (!m_state->uncommitted.append(entry)) {
      commpass::Logger::get().warning(
          "vr: op {} is more than {} ahead of the commit point {}: not kept for a view change", op_number, WINDOW,
          m_state->commit_number);
    }
  }

  /** Mark the client entries of the ops `first .. last` committed, with their payloads: a backup's table, for the
   * replays a new primary answers. It goes by op number, with no copy of the tail. */
  void commit_client_entries(std::uint64_t first, std::uint64_t last) {
    for (std::uint64_t op_number = first; op_number <= last; ++op_number) {
      const LogEntry *entry = m_state->uncommitted.entry(op_number);
      if (entry != nullptr && entry->client_id < MAX_CLIENTS) {
        commit_client_reply(m_state->client_table, entry->client_id, op_number, entry->op);
      }
    }
  }

  // --- the view change ---

  /** Handle the view timer's expiry: the primary sent nothing for the view timeout. The suspicion goes out as
   * START_VIEW_CHANGE for the next view. */
  void on_primary_silent() {
    const std::uint64_t next =
        (m_state->view.status == Status::VIEW_CHANGE ? m_state->pending_view : m_state->view.view) + 1;
    commpass::Logger::get().warning(
        "vr: no PREPARE or COMMIT from the primary for {} ms in view {}: view change to view {}",
        m_config.view_timeout.count(), m_state->view.view, next);
    start_view_change(next);
  }

  /** Join the change to `view`, on this replica's suspicion or on a START_VIEW_CHANGE seen from another. Announce it
   * once and forget the older change's tails. */
  void start_view_change(std::uint64_t view) {
    if (view <= m_state->view.view || (m_state->view.status == Status::VIEW_CHANGE && view < m_state->pending_view)) {
      return;
    }

    // Leave the normal status. A view other than the pending one starts with no headers and no tails.
    if (m_state->view.status == Status::NORMAL) {
      m_state->view.last_normal_view = m_state->view.view;
    }
    if (view != m_state->pending_view) {
      m_state->pending_view = view;
      m_state->heard.clear();
      m_state->tails.clear();
      m_state->merge_pending = false;
    }
    m_state->view.status = Status::VIEW_CHANGE;
    m_timer.reset();  // a stalled change triggers the next view

    if (primary_of(view, m_config.replicas) == m_index
        && std::ranges::none_of(m_state->heard,
                                [this](const DoViewChange &heard) { return heard.replica == m_index; })) {
      // The leader of `view` is one of the f + 1 logs the merge reads. Its own header and tail go in the moment it
      // joins, not when its own START_VIEW_CHANGE quorum fires. A lost suspicion must not merge the others' logs
      // alone and drop an op this replica held committed with the old primary.
      record_do_view_change(m_index, view, m_state->view.last_normal_view, m_state->op_number, m_state->commit_number);
      for (const LogEntry &entry : m_state->uncommitted.tail(m_state->commit_number, m_state->op_number)) {
        const VrMessage message = as_message(MsgType::DO_VIEW_CHANGE_OP, view, entry);
        (void) m_state->tails.offer(m_index, message);
      }
    }

    // Announce the change once per view.
    if (m_state->announced_view < view) {
      m_state->announced_view = view;
      VrMessage announce = start_view_change_message(view);
      send_to_replicas(announce);
    }
  }

  /** Handle the START_VIEW_CHANGE quorum for `view`: f other replicas suspect too. Send the DO_VIEW_CHANGE to the new
   * primary, the header then one message per uncommitted op. The leader sends none: its own entry went in when it
   * joined, and it tries the merge. */
  void on_start_view_change_quorum(std::uint64_t view) {
    start_view_change(view);  // joined already in the common case
    if (view != m_state->pending_view) {
      return;
    }

    const std::uint64_t commit = m_state->commit_number;
    const std::uint64_t last_op = m_state->op_number;
    if (primary_of(view, m_config.replicas) == m_index) {
      try_merge();
      return;
    }

    VrMessage header = do_view_change_message(view, m_state->view.last_normal_view, last_op, commit);
    const commpass::net::Position primary = m_replicas[primary_of(view, m_config.replicas)];
    m_backend.send(primary, header);
    for (const LogEntry &entry : m_state->uncommitted.tail(commit, last_op)) {
      VrMessage message = as_message(MsgType::DO_VIEW_CHANGE_OP, view, entry);
      m_backend.send(primary, message);
    }
  }

  /** Take a DO_VIEW_CHANGE header at the replica that leads its view: join the change, record the header, open its
   * tail's collection and try the merge. */
  void on_do_view_change(commpass::net::Position from, const VrMessage &message) {
    start_view_change(message.view);
    record_do_view_change(index_of(from), message.view, message.last_normal_view, message.op_number,
                          message.commit_number);
    try_merge();
  }

  /** Keep one DO_VIEW_CHANGE header of the pending view for the merge (it replaces an earlier one from the same
   * replica) and open its tail's collection. A header for another view is ignored. */
  void record_do_view_change(std::size_t replica, std::uint64_t view, std::uint64_t last_normal_view,
                             std::uint64_t last_op, std::uint64_t commit) {
    if (view != m_state->pending_view) {
      return;
    }

    std::erase_if(m_state->heard, [replica](const DoViewChange &heard) { return heard.replica == replica; });
    m_state->heard.push_back(DoViewChange{.replica = replica,
                                          .view = view,
                                          .last_normal_view = last_normal_view,
                                          .op_number = last_op,
                                          .commit_number = commit});
    m_state->tails.open(replica, view, last_op, commit);
  }

  /** Merge, once the quorum fired and the chosen sender's tail is complete: install the new view here, send START_VIEW
   * to the others and prepare the uncommitted ops again. */
  void try_merge() {
    if (!m_state->merge_pending || m_state->heard.empty()) {
      return;
    }

    const std::size_t chosen = choose_log(m_state->heard);
    const DoViewChange &best = m_state->heard[chosen];
    if (!m_state->tails.complete(best.replica)) {
      return;  // its ops are still arriving
    }

    // Install the chosen log here, with the highest commit point a header named.
    std::uint64_t commit = 0;
    for (const DoViewChange &heard : m_state->heard) {
      commit = std::max(commit, heard.commit_number);
    }
    const std::vector<LogEntry> tail = m_state->tails.tail(best.replica);
    install(m_state->pending_view, best.op_number, commit, tail);
    m_state->merge_pending = false;
    m_timer.stop();  // the primary keeps no view timer

    VrMessage header = start_view_message(m_state->view.view, m_state->op_number, m_state->commit_number);
    send_to_replicas(header);
    for (const LogEntry &entry : tail) {
      VrMessage message = as_message(MsgType::START_VIEW_OP, m_state->view.view, entry);
      send_to_replicas(message);
    }

    // The ops still uncommitted are prepared again in the new view: the backups acknowledge them and the keyed
    // quorum (fresh rounds on this replica) commits them.
    for (const LogEntry &entry : tail) {
      if (entry.op_number > m_state->commit_number) {
        VrMessage prepare = as_message(MsgType::PREPARE, m_state->view.view, entry);
        prepare.commit_number = m_state->commit_number;
        send_to_replicas(prepare);
      }
    }

    if (backups_log_and_execute(m_config.flags) && best.replica != m_index) {
      // The new primary itself may be the merger whose commit lagged, the chosen log being another replica's. It
      // asks that replica for the committed ops the tail did not carry. It asks after its START_VIEW, so the replica
      // is in the view when the request arrives; the heartbeat's tick asks again if it was not.
      request_state_from(m_replicas[best.replica], first_missing_op(m_state->commit_number), m_state->commit_number);
    }
  }

  /** Take a START_VIEW header: it opens the merged tail's collection, and an empty tail installs at once. */
  void on_start_view(commpass::net::Position from, const VrMessage &message) {
    m_state->installing_view = message.view;
    m_state->installing_op = message.op_number;
    m_state->installing_commit = message.commit_number;

    // The tail the primary sends starts at the chosen log's commit point, which the header carries. The ops below
    // it are committed, and this replica takes the commit point as it is, whether or not its own lagged.
    m_state->tails.open(index_of(from), message.view, message.op_number, message.commit_number);
    try_install(from);
  }

  /** Install the view once the merged tail is complete, and re-arm the timer (a backup again). */
  void try_install(commpass::net::Position from) {
    if (!m_state->installing_view.has_value() || !m_state->tails.complete(index_of(from))) {
      return;
    }

    const std::vector<LogEntry> tail = m_state->tails.tail(index_of(from));
    install(*m_state->installing_view, m_state->installing_op, m_state->installing_commit, tail);
    m_state->installing_view.reset();
    m_timer.reset();
  }

  /** Install the new view's state on this replica. Put the tail's ops into the window, the client table and the
   * uncommitted log, then set the numbers and return to the normal status. */
  void install(std::uint64_t view, std::uint64_t op_number, std::uint64_t commit_number,
               const std::vector<LogEntry> &tail) {
    for (const LogEntry &entry : tail) {
      open_op(m_state->window, entry.op_number, entry.client_id, entry.req_number);
      if (entry.client_id < MAX_CLIENTS) {
        open_client_op(m_state->client_table, entry.client_id, entry.req_number, entry.op_number);
      }
      LogEntry kept = entry;
      kept.view = view;
      (void) m_state->uncommitted.append(kept);
      log_append(entry.op_number, entry.client_id, entry.req_number, entry.op);
    }

    // START_VIEW replaces the log: the op number becomes the top of the merged log. What this replica accepted above
    // it in the old view (a log outside the quorum) is dropped, so one op number never names two ops.
    if (m_state->op_number > op_number) {
      m_state->uncommitted.forget_above(op_number, m_state->op_number);
      // The real log too: an op this replica accepted above the merged top is gone, so an op number issued again
      // meets no stale entry.
      std::erase_if(m_state->log, [op_number](const RealLogEntry &entry) { return entry.op > op_number; });
      m_state->log_contiguous = std::min(m_state->log_contiguous, op_number);
    }
    m_state->op_number = op_number;

    // The commit point rises to the new view's, never back. The ops it passes are committed in the client table.
    const std::uint64_t before = m_state->commit_number;
    m_state->commit_number = std::max(m_state->commit_number, commit_number);
    if (m_state->commit_number != before) {
      commit_client_entries(before + 1, m_state->commit_number);
      m_state->uncommitted.trim(m_state->commit_number);
    }

    // Back to the normal status in the new view. The PREPAREs held in the old view go, and so does the change's state.
    m_state->reorder_buffer.fill(ReorderEntry{});
    const std::uint64_t previous = m_state->view.view;
    m_state->view.view = view;
    m_state->view.last_normal_view = view;
    m_state->view.status = Status::NORMAL;
    m_state->pending_view = view;
    m_state->heard.clear();
    m_state->tails.clear();

    apply_committed();
    if (backups_log_and_execute(m_config.flags) && primary_of(view, m_config.replicas) != m_index) {
      // The ops between this replica's old commit point and the chosen log's were committed and are not in the tail.
      // They are fetched from the primary, filed in order, then applied. The new primary's own hole is handled in
      // try_merge: it asks the chosen log's sender.
      request_state_from(m_replicas[primary_of(view, m_config.replicas)], first_missing_op(m_state->commit_number),
                         m_state->commit_number);
    }

    // At WARNING, the process's default level in every build: a view change is the exceptional event a run's log
    // must show.
    commpass::Logger::get().warning("vr: view change: view {} → {} (primary {}, op {}, commit {})", previous, view,
                                    m_config.peers[primary_of(view, m_config.replicas)].first, m_state->op_number,
                                    m_state->commit_number);
  }

  /** A tail entry as the message of `type` in `view`. */
  static VrMessage as_message(MsgType type, std::uint64_t view, const LogEntry &entry) {
    VrMessage message{};
    message.type = type;
    message.view = view;
    message.op_number = entry.op_number;
    message.client_id = entry.client_id;
    message.req_number = entry.req_number;
    std::memcpy(message.op, entry.op, OP_BYTES);
    return message;
  }

  commpass::Commpass &m_instance;
  commpass::backends::Backend &m_backend;
  const Config &m_config;
  const std::size_t m_index;
  std::shared_ptr<VrState> m_state;

  /** Whom the state is asked from: the primary, or the chosen log's sender for a lagging primary. */
  commpass::net::Position m_fetch_target;

  /** The time of the last GET_STATE: the re-ask is paced at a quarter of the view timeout. */
  std::chrono::steady_clock::time_point m_fetch_asked_at;

  std::vector<commpass::net::Position> m_replicas;
  std::map<std::uint32_t, std::size_t> m_index_of;
  const bool m_multicast_is_a_group;     ///< \see send_to_replicas
  commpass::async::TimerHandle m_timer;  ///< The view timer, stopped while this replica serves as the primary.
  bool m_sent_since_tick{false};         ///< \see heartbeat
};

/**
 * A client node: `load` logical clients, each with its own client id and one outstanding request. The primary's
 * per-client dedup then holds under reordered arrivals. The replies are a routine of the instance's loop, which the
 * client steps itself. The routine, the issue of the next request and the retransmit scan therefore run on this one
 * thread. A retransmission rotates over the replicas (the primary it knows first), and a reply's view names the
 * primary.
 */
class ClientNode {
 public:
  /** Client node `client_node_index` among the client peers: its id range, its per-client state, the replicas'
   * positions. */
  ClientNode(commpass::Commpass &instance, const Config &config, std::uint32_t client_node_index)
      : m_instance(instance), m_backend(instance.backend()), m_config(config), m_client_node_index(client_node_index),
        m_id_base(client_id_base(client_node_index, config.load)), m_in_flight(config.load),
        m_in_flight_alive(config.load, 0), m_send_time(config.load), m_next_req(config.load, 1),
        m_attempts(config.load, 0), m_retransmit_timeout(std::chrono::milliseconds(config.retransmit_ms)) {
    m_rtts.reserve(config.requests);
    m_replicas.reserve(config.replicas);
    for (std::size_t i = 0; i < config.replicas; ++i) {
      m_replicas.push_back(instance.cluster().position(config.peers[i].first));
    }
  }

  /** The first step: register the REPLY routine, for the replies to this node's logical clients. */
  void register_reply_routine() {
    m_instance.receive<VrMessage>(
        [this](commpass::net::Position, const VrMessage &reply) {
          return reply.type == MsgType::REPLY && reply.client_id >= m_id_base
              && reply.client_id < m_id_base + m_config.load;
        },
        [this](commpass::net::Position, VrMessage &reply) { on_reply(reply); });
  }

  /** The second step: start the clock and prime the window. It issues `load` requests, capped at `requests` so a
   * load beyond the run issues no more than it completes. */
  void issue_first_requests() {
    m_start = std::chrono::steady_clock::now();
    const std::uint32_t initial = static_cast<std::uint32_t>(std::min<std::uint64_t>(m_config.load, m_config.requests));
    for (std::uint32_t client = 0; client < initial; ++client) {
      issue_new(client);
    }
  }

  /** Run one iteration: step the loop so the replies reach the routine (the step returns on the first frame or after
   * CLIENT_POLL), then scan for retransmissions. */
  void step() {
    (void) m_instance.step(CLIENT_POLL);
    const auto now = std::chrono::steady_clock::now();
    for (std::uint32_t client = 0; client < m_config.load; ++client) {
      if (m_in_flight_alive[client] != 0 && now - m_send_time[client] > m_retransmit_timeout) {
        resend(client);
      }
    }
  }

  /** Whether every request of the run completed. */
  [[nodiscard]] bool done() const noexcept { return m_completed.load(std::memory_order_relaxed) >= m_config.requests; }

  /** The requests completed so far. */
  [[nodiscard]] std::uint64_t completed() const noexcept { return m_completed.load(std::memory_order_relaxed); }

  /** The requests issued so far (a request completed twice would leave this below `completed()`). */
  [[nodiscard]] std::uint64_t issued() const noexcept { return m_issued.load(std::memory_order_relaxed); }

  /** The replica this node sends new requests to (the last reply's view, or view 0's primary). */
  [[nodiscard]] std::size_t primary_index() const noexcept { return m_primary; }

  /** Set by hand the replica new requests go to (a test addressing a backup). */
  void set_primary_index(std::size_t index) noexcept { m_primary = index; }

  /** Start the watchdog when the configuration has one, register the routine and wait out the settle. Then run the
   * closed loop until every request completed, and print the VR-RESULT line. */
  int run() {
    std::thread watchdog;
    if (m_config.watchdog) {
      watchdog = std::thread([this] { watch(); });
    }

    register_reply_routine();
    std::this_thread::sleep_for(m_config.settle);  // let the replicas reach their run() loops
    issue_first_requests();
    while (!done()) {
      step();
    }

    // Stop the clock before joining the watchdog, which reads `completed` only every WATCHDOG_POLL. Joining first
    // would add up to one poll period of dead time to the measured window and under-report a short run's throughput.
    const auto end = std::chrono::steady_clock::now();
    if (watchdog.joinable()) {
      watchdog.join();
    }

    const double seconds = std::chrono::duration<double>(end - m_start).count();
    const LatencyStats stats = summarize(m_rtts, WARMUP_FRACTION);
    std::cout << "VR-RESULT backend=" << commpass::backends::to_string(m_instance.backend_kind())
              << " requests=" << m_config.requests << " load=" << m_config.load
              << " client_node=" << m_client_node_index << " clients=" << m_config.n_clients
              << " retransmit_ms=" << m_config.retransmit_ms
              << " throughput_ops=" << (static_cast<double>(m_config.requests) / seconds) << " p50_us=" << stats.p50
              << " p99_us=" << stats.p99 << " p999_us=" << stats.p999 << " max_us=" << stats.max
              << " mean_us=" << stats.mean << '\n';
    return 0;
  }

 private:
  /** Run the watchdog: a run not complete after WATCHDOG_BUDGET prints VR-CLIENT-TIMEOUT and ends the process with
   * exit code 2. */
  void watch() const {
    const auto start = std::chrono::steady_clock::now();
    while (!done()) {
      if (std::chrono::steady_clock::now() - start > WATCHDOG_BUDGET) {
        std::cerr << "VR-CLIENT-TIMEOUT: completed " << m_completed.load() << "/" << m_config.requests << "\n";
        std::_Exit(2);
      }
      std::this_thread::sleep_for(WATCHDOG_POLL);
    }
  }

  /** Issue a fresh request of logical client `client`: its next request number, stamped and sent to the primary. */
  void issue_new(std::uint32_t client) {
    VrMessage &message = m_in_flight[client];
    message = {};
    message.type = MsgType::REQ;
    message.client_id = m_id_base + client;  // globally unique across client nodes
    message.req_number = m_next_req[client]++;
    m_send_time[client] = std::chrono::steady_clock::now();
    m_in_flight_alive[client] = 1;
    m_attempts[client] = 0;
    m_backend.send(m_replicas[m_primary], message);
    m_issued.fetch_add(1, std::memory_order_relaxed);
  }

  /** Send the same request again, re-stamped, to the next replica of the rotation (the primary first). */
  void resend(std::uint32_t client) {
    m_send_time[client] = std::chrono::steady_clock::now();
    ++m_attempts[client];
    m_backend.send(m_replicas[next_replica(m_attempts[client], m_config.replicas, m_primary)], m_in_flight[client]);
  }

  /** Take a REPLY for one of this node's clients: learn the primary from its view, record the sample, count it, and
   * issue the next request while there are requests left. */
  void on_reply(const VrMessage &reply) {
    if (reply.view >= m_view_seen) {
      // The primary moves with the view, forward only. A reply from an earlier view delayed past a change does not
      // send the next request back to the old primary. A reply from the view already seen still corrects a wrong
      // index within it (a client that started at a backup).
      m_view_seen = reply.view;
      const std::size_t primary = primary_of(reply.view, m_config.replicas);
      if (primary != m_primary) {
        // The line is at WARNING, the default level, because a run that kills a replica is checked on it in the
        // client's log. It ties the view change to a reply the load got, and a load that ended before the kill has
        // none.
        commpass::Logger::get().warning("vr: the primary changed: {} → {} (view {})", m_config.peers[m_primary].first,
                                        m_config.peers[primary].first, reply.view);
        m_primary = primary;
      }
    }

    // Only the reply this client waits for counts: a late one or a second one is dropped.
    const std::uint32_t client = reply.client_id - m_id_base;  // local logical client
    if (reply.req_number != m_in_flight[client].req_number || m_in_flight_alive[client] == 0) {
      return;
    }

    const auto now = std::chrono::steady_clock::now();
    m_rtts.push_back(std::chrono::duration<double, std::micro>(now - m_send_time[client]).count());
    m_completed.fetch_add(1, std::memory_order_relaxed);
    m_in_flight_alive[client] = 0;
    if (m_issued.load(std::memory_order_relaxed) < m_config.requests) {
      issue_new(client);
    }
  }

  commpass::Commpass &m_instance;
  commpass::backends::Backend &m_backend;
  const Config &m_config;
  const std::uint32_t m_client_node_index;
  const std::uint32_t m_id_base;
  std::vector<commpass::net::Position> m_replicas;
  std::size_t m_primary{0};
  std::uint64_t m_view_seen{0};  ///< The highest view a reply named: the primary follows it forward only.
  std::chrono::steady_clock::time_point m_start;
  std::vector<double> m_rtts;
  std::vector<VrMessage> m_in_flight;

  /** By logical client: 1 while its request is unanswered. A byte per flag, read and written on every reply. */
  std::vector<char> m_in_flight_alive;

  std::vector<std::chrono::steady_clock::time_point> m_send_time;
  std::vector<std::uint32_t> m_next_req;
  std::vector<std::uint32_t> m_attempts;
  std::atomic<std::uint64_t> m_completed{0};
  std::atomic<std::uint64_t> m_issued{0};
  const std::chrono::milliseconds m_retransmit_timeout;  ///< A request unanswered for this long is sent again.
};

}  // namespace vr
