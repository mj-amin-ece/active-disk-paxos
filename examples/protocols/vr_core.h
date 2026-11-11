#pragma once

#include "net/position.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

/*
 * The pure core of the VR example, in the programs' layer. It holds the wire message, the primary's op window and
 * client table, and the backups' reorder buffer. It also holds the three answers a backup gives to a PREPARE
 * (`prepare_kind`, `acceptable_view`), the dedup rule, the latency summary and the variant flags. For the view change
 * it holds the uncommitted log, the merge rule and the collector of the tails. It has no sockets, no backend and no
 * instance. The PREPARE_OK tally is the library's keyed quorum, so the window only records which op reached it. The
 * one commpass type it uses is `net::Position`, the identity of a peer. Used by `examples/vr.cpp` and `vr_replica.h`;
 * pinned by `examples/protocols/tests/vr_test.cpp`.
 */

namespace vr {

/** The size in bytes of the op payload every message carries. */
inline constexpr std::size_t OP_BYTES = 64;

/** The most in-flight ops the primary tracks (its window of slots). */
inline constexpr std::size_t WINDOW = 4096;

/** The most logical clients across every client node: the sum of `load` over the nodes. Each client has one op in
 * flight, so the count must also stay within WINDOW. */
inline constexpr std::size_t MAX_CLIENTS = 2048;

/** The backups' reorder window: PREPAREs that arrive ahead of a gap wait here. */
inline constexpr std::size_t REORDER_BUFFER_SLOTS = 64;

/** A backup's silence bound before it suspects the primary: the default duration of the view timer, whose expiry
 * starts the view change. */
inline constexpr auto VIEW_CHANGE_TIMEOUT = std::chrono::milliseconds{2000};

/**
 * The first logical client id of client node `client_node_index`, counted from 0 among the client peers. With several
 * client nodes, node k owns the contiguous range [client_id_base(k, load), client_id_base(k, load) + load).
 */
constexpr std::uint32_t client_id_base(std::uint32_t client_node_index, std::uint32_t load) {
  return client_node_index * load;
}

/**
 * The message kinds: five for the normal case, five for the view change and two for the state transfer. The state
 * transfer serves a replica whose commit point lagged the chosen log's: it fetches the committed entries the tail did
 * not carry.
 */
enum class MsgType : std::uint8_t {
  REQ,
  PREPARE,
  PREPARE_OK,
  COMMIT,
  REPLY,
  /** A replica's suspicion of the primary: the next view, sent to every other replica. */
  START_VIEW_CHANGE,
  /** To the new primary, the header: the view, the last normal view, the op and commit numbers. */
  DO_VIEW_CHANGE,
  /** One uncommitted op of the sender's tail, after its header. */
  DO_VIEW_CHANGE_OP,
  /** From the new primary, the header: the merged op and commit numbers. */
  START_VIEW,
  /** One op of the merged tail, after its header. */
  START_VIEW_OP,
  /** To the primary of the installed view: the ops `op_number .. commit_number` this replica misses. */
  GET_STATE,
  /** The primary's answer, one committed entry per frame: the view, the op, its client and payload. */
  NEW_STATE_OP
};

/** The one wire message: every kind uses the fields it needs and carries the op payload. */
struct __attribute__((packed)) VrMessage {
  MsgType type{};
  std::uint64_t view{};
  std::uint64_t op_number{};
  std::uint64_t commit_number{};
  std::uint32_t client_id{};
  std::uint32_t req_number{};

  /** DO_VIEW_CHANGE: the last view the sender served in the normal status (the merge rule's first key). */
  std::uint64_t last_normal_view{};
  std::uint8_t op[OP_BYTES]{};
};

// The messages a replica builds, one function per kind. The fields the kind uses are set and every other field is
// zero. A site that sends one names the kind it sends.

/** The COMMIT of `view`: the commit point, which is also the op number it names. An idle primary's heartbeat is one. */
[[nodiscard]] inline VrMessage commit_message(std::uint64_t view, std::uint64_t commit_number) {
  return VrMessage{.type = MsgType::COMMIT, .view = view, .op_number = commit_number, .commit_number = commit_number};
}

/** The REPLY to request `req_number` of `client_id`, whose op is `op_number`. The payload is zero: a replay copies the
 * cached one in. */
[[nodiscard]] inline VrMessage reply_message(std::uint64_t view, std::uint64_t op_number, std::uint64_t commit_number,
                                             std::uint32_t client_id, std::uint32_t req_number) {
  return VrMessage{.type = MsgType::REPLY,
                   .view = view,
                   .op_number = op_number,
                   .commit_number = commit_number,
                   .client_id = client_id,
                   .req_number = req_number};
}

/** The PREPARE of op `op_number` for request `req_number` of `client_id`, with the `OP_BYTES` bytes at `payload`. */
[[nodiscard]] inline VrMessage prepare_message(std::uint64_t view, std::uint64_t op_number, std::uint64_t commit_number,
                                               std::uint32_t client_id, std::uint32_t req_number,
                                               const std::uint8_t *payload) {
  VrMessage message{.type = MsgType::PREPARE,
                    .view = view,
                    .op_number = op_number,
                    .commit_number = commit_number,
                    .client_id = client_id,
                    .req_number = req_number};
  std::memcpy(message.op, payload, OP_BYTES);
  return message;
}

/** The PREPARE_OK for `op_number` in `view`. */
[[nodiscard]] inline VrMessage prepare_ok_message(std::uint64_t view, std::uint64_t op_number) {
  return VrMessage{.type = MsgType::PREPARE_OK, .view = view, .op_number = op_number};
}

/** The START_VIEW_CHANGE for `view`: the sender's suspicion. */
[[nodiscard]] inline VrMessage start_view_change_message(std::uint64_t view) {
  return VrMessage{.type = MsgType::START_VIEW_CHANGE, .view = view};
}

/** The DO_VIEW_CHANGE header for `view`: the sender's last normal view, its last op and its commit point. */
[[nodiscard]] inline VrMessage do_view_change_message(std::uint64_t view, std::uint64_t last_normal_view,
                                                      std::uint64_t op_number, std::uint64_t commit_number) {
  return VrMessage{.type = MsgType::DO_VIEW_CHANGE,
                   .view = view,
                   .op_number = op_number,
                   .commit_number = commit_number,
                   .last_normal_view = last_normal_view};
}

/** The START_VIEW header of `view`: the merged log's top and its commit point. */
[[nodiscard]] inline VrMessage start_view_message(std::uint64_t view, std::uint64_t op_number,
                                                  std::uint64_t commit_number) {
  return VrMessage{.type = MsgType::START_VIEW, .view = view, .op_number = op_number, .commit_number = commit_number};
}

/** The GET_STATE that asks for the committed ops `first .. last` of `view`. */
[[nodiscard]] inline VrMessage get_state_message(std::uint64_t view, std::uint64_t first, std::uint64_t last) {
  return VrMessage{.type = MsgType::GET_STATE, .view = view, .op_number = first, .commit_number = last};
}

/** The NEW_STATE_OP that carries one committed entry: its op number, its client's request and the `OP_BYTES` bytes at
 * `payload`. */
[[nodiscard]] inline VrMessage new_state_op_message(std::uint64_t view, std::uint64_t op_number,
                                                    std::uint32_t client_id, std::uint32_t req_number,
                                                    const std::uint8_t *payload) {
  VrMessage message{.type = MsgType::NEW_STATE_OP,
                    .view = view,
                    .op_number = op_number,
                    .client_id = client_id,
                    .req_number = req_number};
  std::memcpy(message.op, payload, OP_BYTES);
  return message;
}

/** A replica's status: serving its view, or between views. */
enum class Status : std::uint8_t { NORMAL, VIEW_CHANGE };

/** The view a replica is in, the last one it served in the normal status, and its status. */
struct ViewState {
  std::uint64_t view{0};
  std::uint64_t last_normal_view{0};
  Status status{Status::NORMAL};
};

/** The replica that leads `view`: the views rotate over the replicas. */
constexpr std::size_t primary_of(std::uint64_t view, std::size_t replicas) noexcept {
  return static_cast<std::size_t>(view % replicas);
}

/** The replica a client's `attempt`-th send of a request goes to: the primary it knows first, then each other replica
 * in turn. */
constexpr std::size_t next_replica(std::uint32_t attempt, std::size_t replicas, std::size_t primary) noexcept {
  return (primary + attempt) % replicas;
}

/** One op a replica holds since the last commit: what a DO_VIEW_CHANGE_OP and a START_VIEW_OP carry. */
struct LogEntry {
  std::uint64_t op_number{0};
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::uint64_t view{0};
  std::uint8_t op[OP_BYTES]{};
};

/**
 * The ops since the last commit, a ring of WINDOW slots keyed by op number. A backup appends every PREPARE it accepts
 * and the primary every op it opens. The commit cascade trims it, and a view change reads it as the tail it carries.
 */
class UncommittedLog {
 private:
  std::vector<LogEntry> m_ring = std::vector<LogEntry>(WINDOW);
  std::uint64_t m_trimmed_to{0};  ///< The commit point the last trim reached: a trim visits only the ops after it.

 public:
  /**
   * Keep `entry`. Op 0 is refused, and so is an op whose slot another op still holds: the window is full at that
   * distance.
   * \return false when the entry was refused
   */
  bool append(const LogEntry &entry) {
    if (entry.op_number == 0) {
      return false;
    }

    LogEntry &slot = m_ring[entry.op_number % WINDOW];
    if (slot.op_number != 0 && slot.op_number != entry.op_number) {
      return false;
    }

    slot = entry;
    return true;
  }

  /**
   * Forget every op up to `commit_number` (the commit cascade). It visits only the ops between the last commit point
   * trimmed and this one, so a trim costs the ops it commits, never the ring. A walk of the whole ring on every commit
   * advance would slow VR's whole normal case by a third to a half. A lower commit point trims nothing.
   */
  void trim(std::uint64_t commit_number) {
    for (std::uint64_t op = m_trimmed_to + 1; op <= commit_number; ++op) {
      LogEntry &slot = m_ring[op % WINDOW];
      if (slot.op_number == op) {
        slot.op_number = 0;
      }
    }
    m_trimmed_to = std::max(m_trimmed_to, commit_number);
  }

  /** The commit point the last trim reached. */
  [[nodiscard]] std::uint64_t trimmed_to() const noexcept { return m_trimmed_to; }

  /** Forget the ops `top + 1 .. last`. A START_VIEW replaces the log: what this replica accepted above the merged top
   * is dropped. */
  void forget_above(std::uint64_t top, std::uint64_t last) {
    for (std::uint64_t op = top + 1; op <= last; ++op) {
      LogEntry &slot = m_ring[op % WINDOW];
      if (slot.op_number == op) {
        slot.op_number = 0;
      }
    }
  }

  /** The entry of `op_number`, or null when the ring does not hold it (never appended, trimmed, or overwritten). */
  [[nodiscard]] const LogEntry *entry(std::uint64_t op_number) const noexcept {
    const LogEntry &slot = m_ring[op_number % WINDOW];
    return op_number != 0 && slot.op_number == op_number ? &slot : nullptr;
  }

  /** The ops `commit_number + 1 .. op_number` in order, stopping at the first one not held. */
  [[nodiscard]] std::vector<LogEntry> tail(std::uint64_t commit_number, std::uint64_t op_number) const {
    std::vector<LogEntry> out;
    for (std::uint64_t op = commit_number + 1; op <= op_number; ++op) {
      const LogEntry &slot = m_ring[op % WINDOW];
      if (slot.op_number != op) {
        break;
      }
      out.push_back(slot);
    }
    return out;
  }
};

/** A DO_VIEW_CHANGE header as the new primary keeps it for the merge: who sent it and the four numbers it carries. */
struct DoViewChange {
  std::size_t replica{0};
  std::uint64_t view{0};
  std::uint64_t last_normal_view{0};
  std::uint64_t op_number{0};
  std::uint64_t commit_number{0};
};

/**
 * Choose the log by the VR merge rule: the largest last normal view, then the largest op number. A tie goes to the
 * first such sender.
 * \return the index into `heard` of the chosen sender
 */
inline std::size_t choose_log(std::span<const DoViewChange> heard) {
  std::size_t best = 0;
  for (std::size_t i = 1; i < heard.size(); ++i) {
    const DoViewChange &candidate = heard[i];
    const DoViewChange &chosen = heard[best];
    if (candidate.last_normal_view > chosen.last_normal_view
        || (candidate.last_normal_view == chosen.last_normal_view && candidate.op_number > chosen.op_number)) {
      best = i;
    }
  }
  return best;
}

/**
 * The tail ops of a view change, kept per sender once the sender's header has named the view and the range. An op
 * that arrives before its header, or for another view, is dropped. A collection is complete when every op from
 * commit + 1 to op_number is in. One collection per sender, replaced by its next header.
 */
class TailCollector {
 private:
  struct Collection {
    std::uint64_t view{0};
    std::uint64_t op_number{0};
    std::uint64_t commit_number{0};
    std::map<std::uint64_t, LogEntry> ops;
  };

  std::map<std::size_t, Collection> m_open;

 public:
  /** Open `replica`'s collection from its header: the ops `commit_number + 1 .. op_number` of `view` are expected. */
  void open(std::size_t replica, std::uint64_t view, std::uint64_t op_number, std::uint64_t commit_number) {
    m_open[replica] = Collection{.view = view, .op_number = op_number, .commit_number = commit_number, .ops = {}};
  }

  /**
   * Take one op of `replica`'s tail.
   * \return false when the replica has no open header, or the op is of another view or outside the header's range
   */
  bool offer(std::size_t replica, const VrMessage &message) {
    const auto found = m_open.find(replica);
    if (found == m_open.end()) {
      return false;
    }

    Collection &collection = found->second;
    if (message.view != collection.view || message.op_number <= collection.commit_number
        || message.op_number > collection.op_number) {
      return false;
    }

    LogEntry entry{.op_number = message.op_number,
                   .client_id = message.client_id,
                   .req_number = message.req_number,
                   .view = message.view};
    std::memcpy(entry.op, message.op, OP_BYTES);
    collection.ops[message.op_number] = entry;
    return true;
  }

  /** Whether every op of `replica`'s range is in (an empty range is complete once its header is open). */
  [[nodiscard]] bool complete(std::size_t replica) const {
    const auto found = m_open.find(replica);
    return found != m_open.end() && found->second.ops.size() == found->second.op_number - found->second.commit_number;
  }

  /** The ops of `replica`'s tail in order (what is in so far). */
  [[nodiscard]] std::vector<LogEntry> tail(std::size_t replica) const {
    std::vector<LogEntry> out;
    if (const auto found = m_open.find(replica); found != m_open.end()) {
      for (const auto &[op_number, entry] : found->second.ops) {
        (void) op_number;
        out.push_back(entry);
      }
    }
    return out;
  }

  /** Forget every collection (the view change is over). */
  void clear() { m_open.clear(); }
};

/** One slot of the primary's window: the op in it, its client's request, whether its quorum fired and whether it
 * committed. */
struct OpSlot {
  std::uint64_t op{0};  ///< The op that holds this slot, which is slot `op % WINDOW`.
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  bool quorate{false};  ///< The library's keyed quorum of PREPARE_OKs fired for this op.
  bool committed{false};
};

/** What the primary does with a REQ, decided by the client's entry. */
enum class DedupAction : std::uint8_t {
  NEW,
  STALE,
  IN_FLIGHT_REPLAY,
  COMMITTED_REPLAY,
};

/** The client table's entry for one logical client: its last request, the op it got, the cached reply and the node to
 * answer. */
struct __attribute__((packed)) ClientEntry {
  std::uint32_t last_req_number{0};
  std::uint64_t op_number{0};             ///< The op assigned to `last_req_number` (0 is none).
  bool committed{false};                  ///< Whether `op_number` committed: `cached_reply` is valid then.
  std::uint8_t cached_reply[OP_BYTES]{};  ///< The REPLY payload to send again on a retransmission.

  /**
   * The reply destination: the client node's position as its raw value, the struct being packed. Every REQ sets it
   * and `open_client_op` does not clear it, so with several client nodes the reply of a committed op goes to the node
   * that issued its request.
   */
  std::uint16_t client{commpass::net::Position::UNKNOWN};
};

/** A PREPARE a backup holds until the gap before it closes. */
struct __attribute__((packed)) ReorderEntry {
  std::uint64_t op_number{0};  ///< 0 is an empty slot.
  std::uint32_t client_id{0};
  std::uint32_t req_number{0};
  std::uint64_t commit_number{0};
  std::uint64_t view{0};
  std::uint8_t op[OP_BYTES]{};
};

/** Open the window slot of `op_number` for a client's request: no votes, not committed. */
inline void open_op(std::span<OpSlot> window, std::uint64_t op_number, std::uint32_t client_id,
                    std::uint32_t req_number) {
  OpSlot &slot = window[op_number % WINDOW];
  slot.op = op_number;
  slot.client_id = client_id;
  slot.req_number = req_number;
  slot.quorate = false;
  slot.committed = false;
}

/** The op number's bits of the PREPARE_OK quorum's key; the view has the 24 above (\see prepare_ok_key). */
inline constexpr unsigned PREPARE_OK_OP_BITS = 40;

/**
 * The PREPARE_OK quorum's round key: the view above the op number. A later view gives a greater key for any op, so
 * it claims the round's entry. The earlier view's votes for the same op number are then late votes. The op number
 * alone picks the entry (`key % WINDOW == op % WINDOW`: the window as the rounds). A key of the op number alone is
 * not enough: a view change can drop a replica's log above the merged top. The op number issued again would then
 * meet the stale round's votes. The op number has 40 bits here (a trillion ops), the view 24.
 */
[[nodiscard]] constexpr std::uint64_t prepare_ok_key(std::uint64_t view, std::uint64_t op_number) noexcept {
  return (view << PREPARE_OK_OP_BITS) | (op_number & ((std::uint64_t{1} << PREPARE_OK_OP_BITS) - 1));
}

/**
 * Mark `op_number`'s slot quorate: the keyed quorum fired for it.
 * \return false when the slot holds another op
 */
inline bool mark_quorate(std::span<OpSlot> window, std::uint64_t op_number) {
  OpSlot &slot = window[op_number % WINDOW];
  if (slot.op != op_number) {
    return false;
  }
  slot.quorate = true;
  return true;
}

/**
 * Advance `commit_number` over the consecutive quorate ops, as far as `op_number`, and mark each one committed.
 * \return the new commit number
 */
inline std::uint64_t advance_commit(std::span<OpSlot> window, std::uint64_t commit_number, std::uint64_t op_number) {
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

/** Whether `req_number` is at or below the client's last recorded request (a client outside the table is never a
 * duplicate). */
inline bool is_duplicate(std::span<const std::uint32_t> client_table, std::uint32_t client_id,
                         std::uint32_t req_number) {
  if (client_id >= client_table.size()) {
    return false;
  }
  return req_number <= client_table[client_id];
}

/** Record the client's last request (a client outside the table is ignored). */
inline void record_client(std::span<std::uint32_t> client_table, std::uint32_t client_id, std::uint32_t req_number) {
  if (client_id < client_table.size()) {
    client_table[client_id] = req_number;
  }
}

/** The primary's four-way decision on a REQ: new, stale, a replay of an op in flight, a replay of a committed op. */
inline DedupAction dedup_action(std::span<const ClientEntry> table, std::uint32_t client_id, std::uint32_t req_number) {
  if (client_id >= table.size()) {
    return DedupAction::NEW;
  }
  const ClientEntry &entry = table[client_id];
  if (req_number > entry.last_req_number) {
    return DedupAction::NEW;
  }
  if (req_number < entry.last_req_number) {
    return DedupAction::STALE;
  }
  return entry.committed ? DedupAction::COMMITTED_REPLAY : DedupAction::IN_FLIGHT_REPLAY;
}

/** Open a client's entry for its new request: the op it got, not yet committed, the cached reply cleared. */
inline void open_client_op(std::span<ClientEntry> table, std::uint32_t client_id, std::uint32_t req_number,
                           std::uint64_t op_number) {
  if (client_id >= table.size()) {
    return;
  }
  ClientEntry &entry = table[client_id];
  entry.last_req_number = req_number;
  entry.op_number = op_number;
  entry.committed = false;
  std::memset(entry.cached_reply, 0, OP_BYTES);
}

/** Cache the reply of the client's op once it committed (ignored when the entry moved on to another op). */
inline void commit_client_reply(std::span<ClientEntry> table, std::uint32_t client_id, std::uint64_t op_number,
                                const std::uint8_t reply_bytes[OP_BYTES]) {
  if (client_id >= table.size()) {
    return;
  }
  ClientEntry &entry = table[client_id];
  if (entry.op_number != op_number) {
    return;
  }
  std::memcpy(entry.cached_reply, reply_bytes, OP_BYTES);
  entry.committed = true;
}

/**
 * Hold a PREPARE that arrived ahead of a gap.
 * \return false for op 0 or a slot another op holds: the PREPARE is dropped
 */
inline bool reorder_buffer_insert(std::span<ReorderEntry> buffer, const VrMessage &message) {
  if (message.op_number == 0) {
    return false;
  }

  ReorderEntry &slot = buffer[message.op_number % REORDER_BUFFER_SLOTS];
  if (slot.op_number != 0 && slot.op_number != message.op_number) {
    return false;
  }

  slot.op_number = message.op_number;
  slot.client_id = message.client_id;
  slot.req_number = message.req_number;
  slot.commit_number = message.commit_number;
  slot.view = message.view;
  std::memcpy(slot.op, message.op, OP_BYTES);
  return true;
}

/** Take the held PREPARE of `op_number`, if the buffer holds it. */
inline std::optional<ReorderEntry> reorder_buffer_take(std::span<ReorderEntry> buffer, std::uint64_t op_number) {
  ReorderEntry &slot = buffer[op_number % REORDER_BUFFER_SLOTS];
  if (slot.op_number != op_number) {
    return std::nullopt;
  }
  ReorderEntry out = slot;
  slot.op_number = 0;
  return out;
}

/** A backup's three answers to a PREPARE, by its op number against the last op the backup accepted. A duplicate is
 * acknowledged again, the next is accepted and acknowledged, one ahead of a gap is held. */
enum class PrepareKind : std::uint8_t { DUPLICATE, NEXT, GAP };

/** Which answer a PREPARE of `prepare_op` gets from a backup whose last accepted op is `my_op`. */
inline PrepareKind prepare_kind(std::uint64_t prepare_op, std::uint64_t my_op) noexcept {
  if (prepare_op <= my_op) {
    return PrepareKind::DUPLICATE;
  }
  return prepare_op == my_op + 1 ? PrepareKind::NEXT : PrepareKind::GAP;
}

/** Whether a backup in `my_view` acknowledges a PREPARE of `prepare_view`: the paper's "whether the leader has the
 * latest view". It does when the two views are equal. */
inline bool acceptable_view(std::uint64_t prepare_view, std::uint64_t my_view) noexcept {
  return prepare_view == my_view;
}

/** The client's latency summary: the percentiles, the maximum, the mean and the count after the warm-up. */
struct LatencyStats {
  double p50, p99, p999, max, mean;
  std::size_t count;
};

/** The quantiles the summary reports. */
inline constexpr double P50 = 0.50;
inline constexpr double P99 = 0.99;
inline constexpr double P999 = 0.999;

/** Drop the warm-up prefix (`warmup_frac` of the samples), then compute the percentiles over a sorted copy. */
inline LatencyStats summarize(std::vector<double> rtts, double warmup_frac) {
  LatencyStats stats{};
  if (rtts.empty()) {
    return stats;
  }

  const std::size_t drop = std::min(rtts.size(), static_cast<std::size_t>(rtts.size() * warmup_frac));
  rtts.erase(rtts.begin(), rtts.begin() + drop);
  if (rtts.empty()) {
    return stats;
  }

  std::ranges::sort(rtts);
  const auto quantile = [&](double share) {
    return rtts[std::min(rtts.size() - 1, static_cast<std::size_t>(share * (rtts.size() - 1)))];
  };
  double sum = 0;
  for (double const value : rtts) {
    sum += value;
  }

  stats.p50 = quantile(P50);
  stats.p99 = quantile(P99);
  stats.p999 = quantile(P999);
  stats.max = rtts.back();
  stats.mean = sum / static_cast<double>(rtts.size());
  stats.count = rtts.size();
  return stats;
}

// --- the variant flags ---
// One program, its measured configurations chosen by leading `--` options before the positionals. The predicates
// below are what the program gates on.

/** The variant flags: the three configurations the paper measured, and the two controls of the multicast
 * measurement. */
struct Flags {
  /** The primary keeps an append-only log and "executes" committed ops. */
  bool log{false};

  /** The backups log and execute committed ops too. */
  bool execute_replicas{false};

  /** The primary sends a COMMIT to every backup when the commit point advances. */
  bool commit_broadcast{false};

  /** The primary sends to the backups in a send loop on every backend (the control of the measurement). */
  bool unicast{false};

  /** The primary sends to the backups as one multicast on every backend (the group measured against the loop). */
  bool multicast{false};
};

/**
 * Parse the leading `--log`, `--execute-replicas`, `--commit-broadcast`, `--unicast`, `--multicast` words, in any
 * order. `first_positional` receives the index of the first other word. Another `--` word raises
 * `std::invalid_argument`.
 */
inline Flags parse_flags(std::span<char *const> words, std::size_t &first_positional) {
  Flags flags;
  first_positional = 0;
  for (const char *raw : words) {
    const std::string_view word = raw;
    if (!word.starts_with("--")) {
      break;
    }

    if (word == "--log") {
      flags.log = true;
    } else if (word == "--execute-replicas") {
      flags.execute_replicas = true;
    } else if (word == "--commit-broadcast") {
      flags.commit_broadcast = true;
    } else if (word == "--unicast") {
      flags.unicast = true;
    } else if (word == "--multicast") {
      flags.multicast = true;
    } else {
      throw std::invalid_argument("unknown option: " + std::string(word));
    }
    ++first_positional;
  }
  return flags;
}

/** The flag words of a configuration, for the banner a run prints (so a saved log shows what ran). */
inline std::string flag_string(const Flags &flags) {
  std::string out;
  if (flags.log) {
    out += "--log";
  }
  if (flags.execute_replicas) {
    out += std::string(out.empty() ? "" : " ") + "--execute-replicas";
  }
  if (flags.commit_broadcast) {
    out += std::string(out.empty() ? "" : " ") + "--commit-broadcast";
  }
  if (flags.unicast) {
    out += std::string(out.empty() ? "" : " ") + "--unicast";
  }
  if (flags.multicast) {
    out += std::string(out.empty() ? "" : " ") + "--multicast";
  }
  return out;
}

/** Whether the primary keeps the real log and executes committed ops (`--log`). */
inline bool primary_logs(const Flags &flags) noexcept {
  return flags.log;
}

/** Whether the backups keep a log and execute committed ops too (`--execute-replicas`). */
inline bool backups_log_and_execute(const Flags &flags) noexcept {
  return flags.execute_replicas;
}

/** Whether the primary sends an explicit COMMIT when the commit point advances (`--commit-broadcast`). */
inline bool primary_broadcasts_commit(const Flags &flags) noexcept {
  return flags.commit_broadcast;
}

/** Whether a COMMIT may arrive at the backups under the flags (the primary broadcasts) or matter to them (the backups
 * execute). `Replica` registers its COMMIT routine either way: an idle primary's heartbeat is a COMMIT too. */
inline bool backups_handle_commit(const Flags &flags) noexcept {
  return flags.commit_broadcast || flags.execute_replicas;
}

/**
 * Whether the primary sends to the backups as one multicast (the paper's `multicast`) rather than a send loop.
 * `--unicast` says the loop and `--multicast` says the multicast. By default it is the multicast where the backend
 * has a group that the members alone receive: RDMA's hardware group, UDP's configured multicast group. It is the
 * loop where the multicast is a broadcast that every node and the sender's own socket receive and drop: UDP without
 * a group, AF_XDP. That broadcast added eight microseconds to a request in the paper's measurement.
 */
inline bool primary_multicasts(const Flags &flags, bool multicast_is_a_group) noexcept {
  if (flags.unicast) {
    return false;
  }
  return flags.multicast || multicast_is_a_group;
}

}  // namespace vr
