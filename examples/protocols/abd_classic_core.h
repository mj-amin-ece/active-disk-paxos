#pragma once
#include "commpass.h"
#include "runtime/registers/tag.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

/*
 * Classic multi-writer ABD (the programs' layer): the install-if-greater variant, built on the public routine surface
 * (one receive routine plus `Backend::send`). The wire protocol and the replica rule are example code. This is not a
 * fourth rendition of the CAS-ABD of `abd_core.h` but the other algorithm. The library's primitives cannot express it
 * from the client side: they offer the unconditional write and the byte-equality CAS. The classic rule is an
 * order-conditional install, so the merge runs at the replica, on this protocol. Used by `abd_classic.cpp`; the
 * network-free core is pinned by `tests/abd_classic_test.cpp`.
 */

// The algorithm in two phases. The query phase asks every replica for its (tag, value) pair and waits for a majority.
// The propagate phase sends one pair to every replica and waits for a majority of acks. A replica installs a
// propagated pair only when its tag is strictly greater than the one it holds. A write propagates a fresh tag over its
// own value; a read propagates the newest pair it found.
//
// The wire has its own header with its own magic pair, the four kinds QUERY, QUERY_REPLY, PROPAGATE and
// PROPAGATE_ACK, and its own value budget. There is no 512-byte cas cap: nothing ships expected||desired.
//
// The client API is event-driven: `read(on_done)` and `write(value, on_done)`, the callback fired from inside the
// routine chain. Example code cannot pump the loop from within it. The replica half lives in the registered routine,
// dispatched by whoever drives the instance's loop: `Commpass::run()`, or the benchmark's own `Commpass::step()` calls
// through `poll()`. A blocking read or write would have to re-enter the loop from inside a routine, and the loop
// throws `LogicError` (`reentrant-step`) on that. So the routine chain drives completion instead.
//
// The protocol core (`ReplicaState`, `Operation`, `QuorumTracker`) is network-free on purpose: the test drives it
// through hand-built and randomized schedules. Like the other ABD cores this is example code, not library code. It is
// a pure consumer of the public API, with nothing in here that could not be written outside this repository.

namespace abd_classic {

using commpass::registers::Tag;

/**
 * Vote masks are one `std::uint64_t`, and a vote bit is a rank. Ranks span every process, clients included, so the
 * cluster caps at 64 processes, however few of them serve.
 */
inline constexpr std::size_t MAX_NODES = 64;

/**
 * The largest value this wire carries, in bytes. The 1024 reuses the library's arithmetic
 * (`include/runtime/registers/message.h`): header plus value must fit every backend's per-message budget. One bound is
 * the 1500-byte arena slots. The other, on AF_XDP, is the ~1458 bytes of payload a 1500-byte link MTU leaves after the
 * Ethernet, IP and UDP headers. The UMEM frames are 4096 bytes, so the MTU is the binding limit. 24 + 1024 = 1048
 * clears both. Unlike the CAS-ABD message plane, the whole budget is writable: no message ever carries
 * expected||desired, so there is no 512-byte cas cap here.
 */
inline constexpr std::size_t MAX_VALUE_SIZE = 1024;

/** How long a phase may stay silent before it is resent, by default: the default of the library's message plane. */
inline constexpr std::chrono::milliseconds DEFAULT_RETRANSMIT{5};

/** Classic ABD message kinds (one request/reply pair per phase). */
enum class MsgKind : std::uint8_t {
  QUERY = 1,          ///< the query phase's request: send me your (tag, value)
  QUERY_REPLY = 2,    ///< the query phase's reply: my current (tag, value)
  PROPAGATE = 3,      ///< the propagate phase's request: install (tag, value) if strictly newer
  PROPAGATE_ACK = 4,  ///< the propagate phase's reply: installed (or already newer)
};

/**
 * Wire header of every classic-ABD message; the value bytes follow it in the same packet. A frame reaches the receive
 * routine by the tag of its payload type, so another type's frames on the same instance never do. The magic pair is a
 * second check, made by the routine's condition on the frames that carry the tag: 0xAB 0xD0, which reads as "ABD0".
 */
struct __attribute__((packed)) WireHeader {
  static constexpr std::uint8_t MAGIC0 = 0xAB;
  static constexpr std::uint8_t MAGIC1 = 0xD0;

  std::uint8_t magic0{MAGIC0};
  std::uint8_t magic1{MAGIC1};
  MsgKind kind{MsgKind::QUERY};
  std::uint8_t pad{0};           ///< reserved: the slot a version byte would take
  std::uint16_t value_bytes{0};  ///< carried value bytes (0 for QUERY / PROPAGATE_ACK)
  std::uint16_t reserved{0};     ///< the slot a register id would take; one register here
  std::uint64_t op_id{0};
  std::uint64_t tag{0};  ///< Tag::raw of the carried pair (0 when not applicable)
};

/** The header's pinned size: two magic bytes, the kind, the pad, two 16-bit fields, then two 64-bit fields. */
inline constexpr std::size_t WIRE_HEADER_BYTES = 24;
static_assert(sizeof(WireHeader) == WIRE_HEADER_BYTES, "WireHeader is the pinned 24-byte wire layout");
static_assert(offsetof(WireHeader, kind) == 2);
static_assert(offsetof(WireHeader, value_bytes) == 4);
static_assert(offsetof(WireHeader, reserved) == offsetof(WireHeader, value_bytes) + sizeof(std::uint16_t));
static_assert(offsetof(WireHeader, op_id) == 8);
static_assert(offsetof(WireHeader, tag) == 16);
static_assert(std::is_trivially_copyable_v<WireHeader>);

/**
 * One fixed wire struct per value type, as the VR example does: every kind ships the full header plus `sizeof(T)`
 * bytes, zeroed when the kind carries no value. That is what lets the framework's typed receive path size-gate the
 * frame before slicing it. The value travels as a byte array (alignment 1) so spanning it out of a packed, possibly
 * unaligned frame is well-defined.
 */
template<typename T>
struct __attribute__((packed)) WireMessage {
  static_assert(std::is_trivially_copyable_v<T>, "classic-ABD values travel as raw bytes");
  static_assert(sizeof(T) <= MAX_VALUE_SIZE, "value exceeds the one-packet wire budget");

  WireHeader header{};
  std::uint8_t value[sizeof(T)]{};
};

static_assert(sizeof(WireMessage<std::uint16_t>) == sizeof(WireHeader) + 2);
static_assert(offsetof(WireMessage<std::uint16_t>, value) == sizeof(WireHeader));

// --- the protocol core ---
// Network-free by construction: `tests/abd_classic_test.cpp` drives these classes directly through adversarial and
// randomized schedules.

/** Per-phase quorum votes: distinct replica ranks, each counted once. */
class QuorumTracker {
 private:
  std::uint64_t m_votes{0};
  std::size_t m_count{0};

 public:
  /** Clear the votes: the start of a phase. */
  void reset() {
    m_votes = 0;
    m_count = 0;
  }

  /**
   * Record a vote from a replica.
   * \param rank the replica's cluster-wide rank (< MAX_NODES).
   * \return true if this was a fresh vote, false for a duplicate.
   */
  bool add(std::size_t rank) {
    const std::uint64_t bit = std::uint64_t{1} << rank;  // the rank's one bit of the mask
    if ((m_votes & bit) != 0) {
      return false;
    }

    m_votes |= bit;
    ++m_count;
    return true;
  }

  /** Whether `rank` has voted in this phase. */
  [[nodiscard]] bool has(std::size_t rank) const { return ((m_votes >> rank) & 1U) != 0; }

  /** How many distinct ranks have voted in this phase. */
  [[nodiscard]] std::size_t count() const { return m_count; }
};

/**
 * The replica half: the local (tag, value) pair and the monotone install rule. It is mutated only on the thread that
 * steps the loop: by the receive routine, and by the handle's own install on entering the propagate phase. So a plain
 * sequential update needs no lock. Install-if-greater is also what makes this plane need no reply cache: every
 * replica-side message is idempotent. A duplicated or retransmitted PROPAGATE is a no-op, and a re-answered QUERY only
 * reports fresher state.
 */
class ReplicaState {
 private:
  Tag m_tag{};
  std::vector<std::uint8_t> m_value;

 public:
  /** A fresh replica: the zero tag over `value_size` zero bytes. */
  explicit ReplicaState(std::size_t value_size) : m_value(value_size, 0) {}

  /** The tag the replica holds. */
  [[nodiscard]] Tag tag() const { return m_tag; }

  /** The value bytes the replica holds. */
  [[nodiscard]] std::span<const std::uint8_t> value() const { return m_value; }

  /**
   * Install (tag, value) iff tag is strictly greater than the current tag. Strict: a duplicated or retransmitted
   * propagate is a no-op, which is what makes this plane idempotent (tags are unique per write).
   * \return true if the pair was installed.
   */
  bool install(Tag tag, std::span<const std::uint8_t> value) {
    if (!(tag > m_tag)) {
      return false;
    }
    m_tag = tag;
    std::ranges::copy(value, m_value.begin());
    return true;
  }
};

/**
 * Client-side state machine of one in-flight read or write. In multi-writer ABD both operations are the same
 * two-phase quorum shape; they differ only in which pair the propagate phase sends.
 *
 * The proposal floor of a handle (`m_last_seq`, as in `abd_core.h`) lives in this class. Here the `Operation` object
 * is the per-handle client state machine, reused across `start()` calls. `start()` takes a register id although this
 * example has a single register.
 */
class Operation {
 public:
  enum class Kind : std::uint8_t {
    READ,
    WRITE,
  };
  enum class Phase : std::uint8_t {
    IDLE,
    QUERY,
    PROPAGATE,
    DONE,
  };

  /** Begin a fresh operation in the QUERY phase. */
  void start(Kind kind, std::uint16_t reg_id, std::uint64_t op_id, std::size_t value_size,
             std::span<const std::uint8_t> write_value) {
    m_kind = kind;
    m_phase = Phase::QUERY;
    m_did_propagate = false;
    m_op_id = op_id;
    m_reg_id = reg_id;
    m_votes.reset();
    m_max_tag = Tag{};
    m_max_count = 0;
    m_max_value.assign(value_size, 0);
    m_write_value.assign(write_value.begin(), write_value.end());
    m_prop_tag = Tag{};

    // `m_last_seq` survives `start()` on purpose: it is the point of the floor.
  }

  /** Abandon the operation, as on a deadline: late replies fail the phase and operation-id gates. */
  void abort() { m_phase = Phase::IDLE; }

  /**
   * Record a query reply; ignored unless in QUERY with a fresh rank. The newest pair is kept, and the replies that
   * agree with it are counted.
   */
  void on_query_reply(std::size_t rank, Tag tag, std::span<const std::uint8_t> value) {
    if (m_phase != Phase::QUERY || !m_votes.add(rank)) {
      return;
    }

    if (m_max_count == 0 || tag > m_max_tag) {
      m_max_tag = tag;
      m_max_value.assign(value.begin(), value.end());
      m_max_count = 1;
    } else if (tag == m_max_tag) {
      ++m_max_count;
    }
  }

  /** Record a propagate ack; ignored unless in PROPAGATE. */
  void on_propagate_ack(std::size_t rank) {
    if (m_phase != Phase::PROPAGATE) {
      return;
    }
    m_votes.add(rank);
  }

  /**
   * Advance if the current phase collected `quorum` votes. The transitions:
   * - QUERY to DONE for a read whose full quorum agreed on the max tag. That is the fast read of one round trip: the
   *   tag is already durable at a quorum.
   * - QUERY to PROPAGATE otherwise. A write propagates a fresh (seq, wid) with its own value. A read propagates the
   *   max pair it found: the write-back that prevents new-old inversion.
   * - PROPAGATE to DONE.
   * \return the phase after any transition.
   */
  Phase advance(std::size_t quorum, std::uint16_t wid) {
    if (m_phase == Phase::QUERY && m_votes.count() >= quorum) {
      if (m_kind == Kind::READ && m_max_count >= quorum) {
        // Fast read: the full quorum reports the max tag, so it is already durable at a quorum and the write-back
        // would be redundant.
        m_phase = Phase::DONE;
        return m_phase;
      }

      // The tag to propagate: a write mints a fresh one, a read reissues the newest it found.
      if (m_kind == Kind::WRITE) {
        // The proposal floor, adapted from `write_with` of `abd_core.h`: a writer must never propose the same seq
        // twice, not even across an attempt it gave up on. Classic replicas ack unconditionally after the install
        // attempt: install if strictly greater, then PROPAGATE_ACK, whatever the install decided. An aborted then
        // retried write reusing a seq would therefore certify a mixed-value quorum. The replica still holding the
        // (seq, wid) of the aborted attempt with the old bytes refuses the new install as not strictly greater, and
        // acks anyway. One tag then names two values: two successive reads could return the old value and the new one
        // with no write in between. The query's max is therefore only a floor; this handle's own last proposal is the
        // other. Reads are unaffected: their write-back reissues the tag they found with the value they found.
        //
        // The floor is per handle and in memory: a process restart resets it, like every other piece of state here.
        // Nothing persists.
        const std::uint64_t seq = std::max(m_max_tag.seq(), m_last_seq) + 1;
        m_last_seq = seq;
        m_prop_tag = Tag::make(seq, wid);
      } else {
        m_prop_tag = m_max_tag;
      }

      m_votes.reset();
      m_phase = Phase::PROPAGATE;
      m_did_propagate = true;
    } else if (m_phase == Phase::PROPAGATE && m_votes.count() >= quorum) {
      m_phase = Phase::DONE;
    }
    return m_phase;
  }

  /** The phase the operation is in. */
  [[nodiscard]] Phase phase() const { return m_phase; }

  /** Whether the operation is a read or a write. */
  [[nodiscard]] Kind kind() const { return m_kind; }

  /**
   * Whether this is a READ that reached DONE straight out of QUERY: the fast read of one round trip, which skipped the
   * write-back. It is false until the operation is DONE.
   */
  [[nodiscard]] bool took_fast_path() const {
    return m_kind == Kind::READ && m_phase == Phase::DONE && !m_did_propagate;
  }

  /** The operation's id: what pairs a reply with the operation that asked. */
  [[nodiscard]] std::uint64_t op_id() const { return m_op_id; }

  /** The register id `start()` was given. */
  [[nodiscard]] std::uint16_t reg_id() const { return m_reg_id; }

  /** The tag the propagate phase sends: the write's fresh (seq, wid), or the read's max. */
  [[nodiscard]] Tag prop_tag() const { return m_prop_tag; }

  /** The newest tag the query phase found. */
  [[nodiscard]] Tag max_tag() const { return m_max_tag; }

  /** The value the propagate phase sends: the write's value, or the read's max value. */
  [[nodiscard]] std::span<const std::uint8_t> prop_value() const {
    return m_kind == Kind::WRITE ? m_write_value : m_max_value;
  }

  /** The value a completed READ returns. */
  [[nodiscard]] std::span<const std::uint8_t> result() const { return m_max_value; }

  /** The votes of the current phase. */
  [[nodiscard]] const QuorumTracker &votes() const { return m_votes; }

 private:
  Kind m_kind{Kind::READ};
  Phase m_phase{Phase::IDLE};

  /** Set on the move from QUERY to PROPAGATE: what tells a read that wrote back from a fast one. */
  bool m_did_propagate{false};
  std::uint64_t m_op_id{0};
  std::uint16_t m_reg_id{0};
  QuorumTracker m_votes;
  Tag m_max_tag{};
  std::vector<std::uint8_t> m_max_value;
  std::size_t m_max_count{0};
  std::vector<std::uint8_t> m_write_value;
  Tag m_prop_tag{};

  /** Monotone floor on this handle's proposals. \see advance */
  std::uint64_t m_last_seq{0};
};

// --- the network glue ---

/**
 * The replica set of a run: the first `count` peer-list entries, by name, in list order.
 *
 * List order, not rank order: the peer list is the one thing every process is handed identically and a human wrote
 * deliberately. The servers come first in it, so "the first S entries" and "the machines meant to serve" are the
 * same set, whatever (IP, port) order the ranks come out in. The addresses are not consulted at all: a client
 * co-hosted with a server is a client because of where it sits in the list.
 *
 * \param peers the `(name, ip[:port])` list handed to `Commpass::init`
 * \param count how many leading entries serve (clamped to the list size)
 * \return the serving node names
 */
[[nodiscard]] inline std::vector<std::string> server_names(const commpass::Commpass::RemoteNodesList &peers,
                                                           std::size_t count) {
  std::vector<std::string> names;
  count = std::min(count, peers.size());
  names.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    names.push_back(peers[i].first);
  }
  return names;
}

/**
 * Whether `name` hosts a replica in this run.
 * \param servers the replica set (\see server_names)
 * \param name a node name
 * \return true if that node serves
 */
[[nodiscard]] inline bool is_server(const std::vector<std::string> &servers, const std::string &name) {
  return std::ranges::find(servers, name) != servers.end();
}

/**
 * A linearizable multi-writer register: classic install-if-greater ABD over this example's own wire protocol. One
 * handle per node, both halves in one object. The replica half serves QUERY and PROPAGATE from the registered routine.
 * The client half runs at most one operation in flight, its completion fired as a callback from inside the same
 * routine chain.
 *
 * The replica set is a subset of the cluster: the nodes named at construction host the register and vote. Everyone
 * else is a pure client that issues operations and serves nothing. Ranks still span every node (see the constructor).
 */
template<typename T>
class AtomicRegister {
  static_assert(std::is_trivially_copyable_v<T>, "classic-ABD values travel as raw bytes");
  static_assert(std::is_default_constructible_v<T>, "read() constructs the out value");
  static_assert(sizeof(T) <= MAX_VALUE_SIZE, "value exceeds the one-packet wire budget");

  using Wire = WireMessage<T>;

 public:
  using ReadCallback = std::function<void(T)>;
  using WriteCallback = std::function<void()>;

  /**
   * Build this node's handle: number the ranks, mark the ones that serve, and register the receive routine of both
   * halves.
   *
   * Throws `std::runtime_error` in two cases:
   * - the cluster exceeds `MAX_NODES` processes ("abd_classic supports at most 64 nodes");
   * - no listed server is a node of this cluster ("ABD classic: no listed server is in this cluster"). An empty
   *   replica set would give a quorum of one that nobody can vote for, and every operation would hang in its query
   *   phase.
   * \param instance the discovered cluster this handle runs on
   * \param servers the names of the nodes that host the replica (\see server_names). Every node must be handed the
   *        same set, or the cluster would not agree on what a quorum is. The replica set is a set of names, so the
   *        local node needs a name too: `Commpass::init` must have been given a peer list containing this process.
   * \param retransmit how long a phase may stay silent before it is resent
   */
  explicit AtomicRegister(commpass::Commpass &instance, const std::vector<std::string> &servers,
                          std::chrono::milliseconds retransmit = DEFAULT_RETRANSMIT)
      : m_backend(instance.cluster().remotes().empty() ? nullptr : &instance.backend()),
        m_step([&instance](std::chrono::milliseconds wait) { return instance.step(wait); }), m_retransmit(retransmit),
        m_replica(sizeof(T)) {
    auto &cluster = instance.cluster();
    m_cluster = &cluster;
    if (cluster.size() > MAX_NODES) {
      throw std::runtime_error("abd_classic supports at most 64 nodes");
    }

    // A rank is a node's position: the cluster numbered every node from the peer list sorted by (IP, port), the same
    // identity the library's engine uses. The slot of this node stays null.
    m_rank_to_remote.assign(cluster.size(), nullptr);
    for (const auto &remote : cluster.remotes()) {
      m_rank_to_remote[remote.position().index()] = &remote;
    }

    // Ranks span every process, servers and clients alike, because a rank is what a vote bit and a wid are addressed
    // by. A client mints tags under its own wid, so it needs an identity in the same space. Serving is a separate,
    // per-rank flag: only the named servers host the pair, answer QUERY and PROPAGATE and count towards the quorum.
    // That is the member and replica split the library's engine draws from `system::Role`. Here it is drawn from the
    // run's own `servers` list. `Options::role` governs only the library's registers, which this plane never creates,
    // so the split has to be the example's own.
    m_rank_serves.assign(m_rank_to_remote.size(), false);
    for (std::size_t rank = 0; rank < m_rank_to_remote.size(); ++rank) {
      const commpass::system::RemoteSystem *remote = m_rank_to_remote[rank];
      m_rank_serves[rank] = is_server(servers, remote == nullptr ? cluster.local().name() : remote->name());
      if (m_rank_serves[rank]) {
        ++m_replicas;
      }

      // The null slot is this node: its rank is also its wid.
      if (remote == nullptr) {
        m_local_rank = rank;
        m_wid = static_cast<std::uint16_t>(rank);
        m_serves = m_rank_serves[rank];
      }
    }

    // Not one listed server is in this cluster: a typo in the server names, a handle built before discovery, or a
    // `servers` list from another deployment. It degrades silently and badly. An empty replica set makes `quorum()`
    // 0/2 + 1 = 1, which nobody can ever vote for. A client's own state is not a replica and the fan-out addresses no
    // one. Every operation would stay in its query phase forever and the run would hang with nothing logged. So the
    // constructor throws here, where the names are in view. The throw also comes before the receive routine below
    // captures `this`, so it cannot leave a dangling handler in the instance's routine chain. The library does the
    // same for its own registers: `Commpass::create_register` throws on an empty replica set.
    if (m_replicas == 0) {
      throw std::runtime_error("ABD classic: no listed server is in this cluster");
    }

    // One receive routine serves both protocol halves, dispatching on the wire kind. The library-internal raw routine
    // (`RoutineTable::register_receive_raw`) is not on the public surface, and does not need to be. The typed receive
    // path offers this routine only the frames of `Wire` and drops a short one before the condition runs. The
    // condition itself only checks the magic pair.
    instance.receive<Wire>(
        [](commpass::net::Position, const Wire &message) {
          return message.header.magic0 == WireHeader::MAGIC0 && message.header.magic1 == WireHeader::MAGIC1;
        },
        [this](commpass::net::Position from, Wire &message) { handle(from, message); });
  }

  // Neither copyable nor movable. The registered routine captured `this`, and a second live handle would fork the
  // proposal floor of the `Operation`. That is the same tag-reuse bug the move-only rule of `abd_core.h` exists to
  // prevent.
  AtomicRegister(const AtomicRegister &) = delete;
  AtomicRegister(AtomicRegister &&) = delete;
  AtomicRegister &operator=(const AtomicRegister &) = delete;
  AtomicRegister &operator=(AtomicRegister &&) = delete;
  ~AtomicRegister() = default;

  /**
   * Read linearizably. `on_done` fires with the value from inside the routine chain (or synchronously, on a cluster
   * whose quorum is this node alone). Throws `std::runtime_error` when an operation is already in flight.
   */
  void read(ReadCallback on_done) {
    require_idle();
    m_read_callback = std::move(on_done);
    start_op(Operation::Kind::READ, {});
  }

  /**
   * Write linearizably. `on_done` fires from inside the routine chain. Throws `std::runtime_error` when an operation
   * is already in flight.
   */
  void write(const T &value, WriteCallback on_done) {
    require_idle();
    m_write_callback = std::move(on_done);
    start_op(Operation::Kind::WRITE, {reinterpret_cast<const std::uint8_t *>(&value), sizeof(T)});
  }

  /**
   * Drive the protocol for up to `wait`. First one iteration of the instance's loop (`Commpass::step`): the registered
   * routine serves the replica half and feeds the client half. Then the current phase is retransmitted to the
   * still-silent replicas if `retransmit` elapsed since the last fan-out. The benchmark's closed loop calls this
   * instead of `Commpass::run()` while it measures.
   *
   * Retransmission works as in the VR example's client (`ClientNode` in `vr_replica.h`): a timestamp checked between
   * steps, on the loop thread like every send. Resending is safe by idempotence: install is strict-greater and the
   * vote trackers dedupe.
   */
  void poll(std::chrono::milliseconds wait) {
    if (m_backend != nullptr) {
      (void) m_step(wait);
    }
    if (in_flight() && std::chrono::steady_clock::now() - m_last_send > m_retransmit) {
      send_phase();
    }
  }

  /** Reads that completed in one round trip (no write-back), per node. */
  [[nodiscard]] std::uint64_t fast_reads() const { return m_fast_reads; }

  /** How many nodes host the replica. The quorum is a majority of these. */
  [[nodiscard]] std::size_t replicas() const { return m_replicas; }

  /** How many processes the ranks and the wids span: the whole cluster, servers and clients alike. */
  [[nodiscard]] std::size_t ranks() const { return m_rank_to_remote.size(); }

  /**
   * Whether this node hosts the replica. A node that does not answers no QUERY and no PROPAGATE, not even its own, and
   * casts no vote.
   */
  [[nodiscard]] bool serves() const { return m_serves; }

  /** This node's writer id: its rank. */
  [[nodiscard]] std::uint16_t wid() const { return m_wid; }

  /** Whether an operation is in one of its two phases (a handle runs at most one at a time). */
  [[nodiscard]] bool in_flight() const {
    return m_op.phase() == Operation::Phase::QUERY || m_op.phase() == Operation::Phase::PROPAGATE;
  }

 private:
  commpass::backends::Backend *m_backend;  ///< null on a single node, which has no backend

  /** One iteration of the instance's loop: what `poll()` drives the protocol with. */
  std::function<bool(std::chrono::milliseconds)> m_step;
  const commpass::system::Cluster *m_cluster{nullptr};
  std::chrono::milliseconds m_retransmit;
  ReplicaState m_replica;
  Operation m_op;
  std::vector<const commpass::system::RemoteSystem *> m_rank_to_remote;  ///< by rank (the position); nullptr at self
  std::vector<bool> m_rank_serves;                                       ///< by rank: whether it hosts the replica
  std::size_t m_replicas{0};
  std::size_t m_local_rank{0};
  bool m_serves{false};
  std::uint16_t m_wid{0};
  std::uint64_t m_next_op_id{1};
  std::uint64_t m_fast_reads{0};
  ReadCallback m_read_callback;
  WriteCallback m_write_callback;
  std::chrono::steady_clock::time_point m_last_send;

  /**
   * A majority of the replicas: the clients are not part of any quorum. The constructor throws on an empty replica
   * set, because nobody could cast the one vote this would then ask for.
   */
  [[nodiscard]] std::size_t quorum() const { return (m_replicas / 2) + 1; }

  /** The rank of a sender. */
  [[nodiscard]] static std::size_t rank_of(commpass::net::Position from) {
    return from.index();  // the rank is the position
  }

  /** Refuse a second operation while one is in flight: a handle runs one at a time. */
  void require_idle() const {
    if (in_flight()) {
      throw std::runtime_error("abd_classic: an operation is already in flight on this handle");
    }
  }

  /** Start an operation in its query phase: the local replica answers first, then the QUERY fans out. */
  void start_op(Operation::Kind kind, std::span<const std::uint8_t> write_value) {
    m_op.start(kind, 0, m_next_op_id++, sizeof(T), write_value);

    // The local replica answers first, without a packet, if this node hosts one at all. A client's own state is not a
    // replica of anything, so voting with it would inflate every quorum by one.
    if (m_serves) {
      m_op.on_query_reply(m_local_rank, m_replica.tag(), m_replica.value());
    }
    advance_op();
    if (m_op.phase() == Operation::Phase::QUERY) {
      send_phase();
    }

    // An operation whose quorum is this node alone completes here. Every other one completes from a later packet,
    // through the routine chain.
    maybe_complete();
  }

  /**
   * Advance the operation after a vote. On the move from QUERY to PROPAGATE the local replica, where there is one,
   * installs and votes first. Then the PROPAGATE fans out, unless that vote already completed the quorum.
   */
  void advance_op() {
    const auto before = m_op.phase();
    const auto after = m_op.advance(quorum(), m_wid);
    if (before == Operation::Phase::QUERY && after == Operation::Phase::PROPAGATE) {
      if (m_serves) {
        m_replica.install(m_op.prop_tag(), m_op.prop_value());
        m_op.on_propagate_ack(m_local_rank);
      }
      (void) m_op.advance(quorum(), m_wid);
      if (m_op.phase() == Operation::Phase::PROPAGATE) {
        send_phase();
      }
    }
  }

  /** Fire the completion callback if the operation just reached DONE. */
  void maybe_complete() {
    if (m_op.phase() != Operation::Phase::DONE) {
      return;
    }
    if (m_op.took_fast_path()) {
      ++m_fast_reads;
    }

    // Move the callback out before invoking it: the callback typically issues the next operation (the benchmark's
    // closed loop chains from here), and that re-entry must find the handle idle.
    if (m_op.kind() == Operation::Kind::READ) {
      T out{};
      std::memcpy(&out, m_op.result().data(), sizeof(T));
      const ReadCallback done = std::move(m_read_callback);
      m_read_callback = nullptr;
      done(out);
    } else {
      const WriteCallback done = std::move(m_write_callback);
      m_write_callback = nullptr;
      done();
    }
  }

  /**
   * Handle one received message, both halves. The replica half answers a QUERY with its pair and a PROPAGATE with an
   * install then an ack. The client half gates a reply on the phase and the operation id, records the vote and
   * advances.
   */
  void handle(commpass::net::Position from, const Wire &message) {
    const WireHeader header = message.header;  // copied out of the (unaligned) frame
    const std::size_t expected_bytes =
        header.kind == MsgKind::QUERY_REPLY || header.kind == MsgKind::PROPAGATE ? sizeof(T) : 0;
    if (header.value_bytes != expected_bytes) {
      return;  // wrong-size or garbled message: drop
    }
    const std::span<const std::uint8_t> value{message.value, sizeof(T)};

    // The replica half exists only on a server. A client that answered a QUERY would vote its own never-installed
    // pair into someone's quorum. So a request reaching a non-server is dropped silently, exactly like a stale reply:
    // the sender's retransmission timer is what covers it. In a correct run no request is addressed here at all
    // (`send_phase` only fans out to serving ranks).
    if (!m_serves && (header.kind == MsgKind::QUERY || header.kind == MsgKind::PROPAGATE)) {
      return;
    }

    switch (header.kind) {
      // The replica half: answer a request.
      case MsgKind::QUERY: send_to(from, MsgKind::QUERY_REPLY, header.op_id, m_replica.tag(), m_replica.value()); break;
      case MsgKind::PROPAGATE:
        // Install before acking: quorum intersection needs "received and processed", not merely "replied" (ABD Lemma
        // 4.4). Reordering these two lines silently downgrades the register from atomic to regular.
        m_replica.install(Tag{header.tag}, value);
        send_to(from, MsgKind::PROPAGATE_ACK, header.op_id, Tag{header.tag}, {});
        break;

      // The client half: count a reply towards the operation in flight.
      case MsgKind::QUERY_REPLY:
        if (m_op.phase() != Operation::Phase::QUERY || header.op_id != m_op.op_id()) {
          return;  // stale or cross-phase reply
        }
        m_op.on_query_reply(rank_of(from), Tag{header.tag}, value);
        advance_op();
        maybe_complete();
        break;
      case MsgKind::PROPAGATE_ACK:
        if (m_op.phase() != Operation::Phase::PROPAGATE || header.op_id != m_op.op_id()) {
          return;
        }
        m_op.on_propagate_ack(rank_of(from));
        (void) m_op.advance(quorum(), m_wid);
        maybe_complete();
        break;
    }
  }

  /** Send one message of `kind` to `target`: the header, then `value` when the kind carries one (zeros otherwise). */
  void send_to(commpass::net::Position target, MsgKind kind, std::uint64_t op_id, Tag tag,
               std::span<const std::uint8_t> value) {
    Wire wire{};
    wire.header.kind = kind;
    wire.header.value_bytes = static_cast<std::uint16_t>(value.size());
    wire.header.op_id = op_id;
    wire.header.tag = tag.raw;
    if (!value.empty()) {
      std::memcpy(wire.value, value.data(), value.size());
    }
    m_backend->send(target, wire);
  }

  /** (Re)send the current phase to every replica that has not voted yet. */
  void send_phase() {
    const bool query = m_op.phase() == Operation::Phase::QUERY;
    for (std::size_t rank = 0; rank < m_rank_to_remote.size(); ++rank) {
      if (m_rank_to_remote[rank] == nullptr || !m_rank_serves[rank] || m_op.votes().has(rank)) {
        continue;  // ourselves, a fellow client, or a replica that already answered
      }
      if (query) {
        send_to(commpass::net::Position{static_cast<std::uint16_t>(rank)}, MsgKind::QUERY, m_op.op_id(), Tag{}, {});
      } else {
        send_to(commpass::net::Position{static_cast<std::uint16_t>(rank)}, MsgKind::PROPAGATE, m_op.op_id(),
                m_op.prop_tag(), m_op.prop_value());
      }
    }

    m_last_send = std::chrono::steady_clock::now();
  }
};

}  // namespace abd_classic
