#include "runtime/registers/engine.h"

#include "meta/payload_tag.h"
#include "net/header/frame_header.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <fmt/format.h>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>

/*
 * The register engine (layer 8, runtime): the two identity spaces built at construction, `create`'s gates, the
 * replica side (the routine, the refusal, the exactly-once serve) and the client batches. A batch is begun, filled,
 * issued, then completed by the replies, the deadline, the retransmission cron or the one-sided completions. The
 * one-sided plane's posts are at the end. `runtime/registers/engine.h` states each function's contract.
 */

namespace commpass::registers {

/** Jacobson's weights: the variance keeps three quarters of itself per sample, the mean seven eighths; the interval is
 * the mean plus four variances. */
constexpr long RTTVAR_WEIGHT_KEPT = 3;
constexpr long RTTVAR_WEIGHT_TOTAL = 4;
constexpr long SRTT_WEIGHT_KEPT = 7;
constexpr long SRTT_WEIGHT_TOTAL = 8;
constexpr long INTERVAL_VARIANCE_MULTIPLE = 4;

/** The variance's first value: the first sample has no mean to deviate from, so the variance starts at half of it. */
constexpr long RTTVAR_FIRST_SAMPLE_DIVISOR = 2;

namespace {

/** The bit of replica `rank` in a replica mask. */
constexpr std::uint64_t rank_bit(std::size_t rank) {
  return std::uint64_t{1} << rank;
}

/**
 * A batch's generation and its op id have one layout: a counter in the high bits, the batch's index in the low
 * `Engine::BATCH_INDEX_BITS`. This builds one from the two.
 */
constexpr std::uint64_t with_batch_index(std::uint64_t counter, std::size_t batch_index) {
  return (counter << Engine::BATCH_INDEX_BITS) | batch_index;
}

/**
 * The batch index a generation or an op id carries: its low `Engine::BATCH_INDEX_BITS`. The count of indices is a
 * power of two, so the mask is the count less one.
 */
constexpr std::size_t batch_index_of(std::uint64_t id) {
  return id & (Engine::MAX_BATCHES_IN_FLIGHT - 1);
}

/** The bytes a CAS carries per replica: the expected value, then the desired one. */
constexpr std::size_t cas_payload_bytes(std::size_t value_size) {
  return 2 * value_size;
}

/** Where replica `rank`'s CAS operands start in a batch's operand buffer, one CAS payload per rank. */
constexpr std::size_t operands_offset(std::size_t rank, std::size_t value_size) {
  return rank * cas_payload_bytes(value_size);
}

/**
 * Refuses the retransmission options the engine cannot run with, whatever plane the register takes. The resend
 * interval is the period of a cron and is clamped between the floor and the ceiling: both are positive and the
 * floor is at most the ceiling. The give-up bound is `give_up_after` ceilings, and the product must fit in the
 * nanoseconds it is counted in.
 * \throws `ConfigError` (`register-config`) when an option breaks one of these rules; the message names the values.
 */
void require_valid_options(const std::string &name, const RegisterOptions &options) {
  if (options.retransmit <= std::chrono::milliseconds::zero()) {
    throw ConfigError(
        ErrorCode::REGISTER_CONFIG,
        fmt::format("register {}: retransmit is {} ms: the ceiling of the resend interval must be positive", name,
                    options.retransmit.count()));
  }
  if (options.retransmit_floor <= std::chrono::microseconds::zero()) {
    throw ConfigError(
        ErrorCode::REGISTER_CONFIG,
        fmt::format("register {}: retransmit_floor is {} us: the floor of the resend interval must be positive", name,
                    options.retransmit_floor.count()));
  }

  // The range of the ceiling is checked before the two intervals are compared, because the comparison converts the
  // ceiling to the finer unit, which must fit too. The backed-off interval doubles before it is capped at the
  // ceiling, so twice the ceiling must fit: the bound is half the clock's range. A count of zero is no bound on the
  // silence, so the ceiling alone is checked.
  const auto longest = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::nanoseconds::max()) / 2;
  const std::size_t ceilings = std::max<std::size_t>(options.give_up_after, 1);
  if (static_cast<std::size_t>(options.retransmit.count()) > static_cast<std::size_t>(longest.count()) / ceilings) {
    throw ConfigError(
        ErrorCode::REGISTER_CONFIG,
        fmt::format(
            "register {}: give_up_after ({}) ceilings of retransmit ({} ms) overflow the engine's clock, which counts nanoseconds",
            name, options.give_up_after, options.retransmit.count()));
  }

  if (options.retransmit_floor > options.retransmit) {
    throw ConfigError(
        ErrorCode::REGISTER_CONFIG,
        fmt::format(
            "register {}: retransmit_floor ({} us) is above retransmit ({} ms): the floor of the resend interval is at most its ceiling",
            name, options.retransmit_floor.count(), options.retransmit.count()));
  }
}

}  // namespace

Engine::Engine(backends::Backend *backend, system::Cluster &cluster, runtime::Loop &loop)
    : m_backend(backend), m_cluster(cluster), m_loop(loop), m_actions(loop.routines()),
      m_local_role(cluster.local().role()) {
  // The cap is on the members, because a writer id is a member rank. The replica set is a subset of the members, so
  // a batch's vote mask, one bit per replica rank, fits under the same cap.
  const std::size_t members = cluster.size();
  if (members > MAX_REPLICAS) {
    throw ConfigError(ErrorCode::REGISTER_CONFIG,
                      fmt::format("the registers support at most {} members", MAX_REPLICAS));
  }

  // A member's rank is its position: the cluster numbered every node, self included, from the peer list sorted by
  // (IP, port). The replica space is the positions filtered to `Role::MEMBER`, the nodes that host value slots, serve
  // and vote.
  m_member_to_remote.resize(members);
  m_member_to_replica.assign(members, NO_REPLICA);
  m_local_wid = static_cast<std::uint16_t>(cluster.self().value);
  for (std::size_t member = 0; member < members; ++member) {
    const net::Position position{static_cast<std::uint16_t>(member)};
    const system::RemoteSystem *remote = position == cluster.self() ? nullptr : cluster.find_remote(position);
    m_member_to_remote[member] = remote;
    const system::Role role = remote == nullptr ? m_local_role : remote->role();
    if (role == system::Role::MEMBER) {
      m_member_to_replica[member] = m_replica_to_member.size();
      if (remote == nullptr) {
        m_local_replica = m_replica_to_member.size();
      }
      m_replica_to_member.push_back(member);
    }
  }

  // The batch indices, lowest first. Each owns a deadline and a retransmission timer of the loop, created when the
  // index is first awaited on.
  m_free_batch_indices.reserve(MAX_BATCHES_IN_FLIGHT);
  for (std::size_t batch_index = MAX_BATCHES_IN_FLIGHT; batch_index-- > 0;) {
    m_free_batch_indices.push_back(batch_index);
  }

  m_round_trips.assign(replicas(), RoundTrip{});
  m_engine_marks.assign(replicas(), false);
  m_retired.assign(replicas(), false);
  m_last_frame.assign(replicas(), async::NEVER);
  m_batch_states.resize(MAX_BATCHES_IN_FLIGHT);

  // The one-sided plane is asked of the backend. It is null on a backend without one and on a single node, which is
  // what the one-sided gate of `create()` reads.
  m_one_sided = backend == nullptr ? nullptr : backend->one_sided();
  if (m_one_sided != nullptr) {
    // The backend has one drain, and it delivers here whichever call dequeues the completion. A batch's own
    // completion resolves its rank, and anything else is a straggler.
    m_one_sided->set_completion_handler(
        [this](const backends::OneSided::Completion &completion) { on_one_sided_completion(completion); });
  }
}

Engine::~Engine() {
  if (m_one_sided != nullptr) {
    m_one_sided->set_completion_handler({});
  }
}

bool Engine::one_sided_supported() const {
  if (m_one_sided == nullptr || !m_one_sided->supported()
      || !m_cluster.local().interface().is_rdma_atomic_supported()) {
    return false;
  }
  return std::ranges::all_of(m_replica_to_member, [this](std::size_t member) {
    const auto *remote = m_member_to_remote[member];
    return remote == nullptr || m_one_sided->remote_words(net::Position{static_cast<std::uint16_t>(member)}) > 0;
  });
}

std::size_t Engine::one_sided_words_left() const {
  if (!one_sided_supported()) {
    return 0;
  }
  // The count is the smallest plane among this node's own and the ones the replicas advertised. The local count is a
  // valid term on any role. A CLIENT advertises 0 to its peers and still keeps its atomic region allocated, so
  // `words()` reports the full plane: a CLIENT initiates, and the landing rings live there.
  std::size_t words = m_one_sided->words();
  for (const std::size_t member : m_replica_to_member) {
    const auto *remote = m_member_to_remote[member];
    if (remote != nullptr) {
      words = std::min(
          words,
          static_cast<std::size_t>(m_one_sided->remote_words(net::Position{static_cast<std::uint16_t>(member)})));
    }
  }
  return words > m_next_word ? words - m_next_word : 0;
}

std::uint16_t Engine::create(const std::string &name, std::size_t value_size, const RegisterOptions &options) {
  // Without a replica nobody would host the register's value slot. A single node that is a MEMBER is its own
  // one-replica cluster, served inline. A single CLIENT, or a cluster of clients only, has nothing to talk to.
  if (m_replica_to_member.empty()) {
    throw ConfigError(ErrorCode::REGISTER_CONFIG, "a register needs at least one replica in the cluster");
  }
  if (value_size == 0 || value_size > MAX_VALUE_SIZE) {
    throw ConfigError(ErrorCode::REGISTER_CONFIG, "register value size unsupported: " + name);
  }
  require_valid_options(name, options);

  // The id is the hash of the name, the same on every node whatever the creation order. Nothing is exchanged at
  // bootstrap: every request carries its size and its plane in the header, and the replica checks them.
  const std::uint16_t id = register_id(name);
  if (const auto existing = m_registers.find(id); existing != m_registers.end()) {
    if (existing->second.name == name) {
      throw ConfigError(ErrorCode::REGISTER_CONFIG, "register already exists: " + name);
    }
    throw ConfigError(
        ErrorCode::REGISTER_TAG_COLLISION,
        fmt::format("registers {} and {} share the id {:#06x}: rename one of them", existing->second.name, name, id));
  }

  // The plane. An explicit ONE_SIDED throws the first gate it fails. AUTO takes the one-sided plane when every gate
  // holds and the message plane otherwise, and logs which. The error code says the kind of cause: `register-config`
  // for a register the rules refuse, `plane-unsupported` for a plane this instance does not have.
  const std::optional<GateFailure> gate = options.plane == Plane::MESSAGE ? std::nullopt : one_sided_gate(value_size);
  const bool one_sided = options.plane != Plane::MESSAGE && !gate.has_value();
  if (options.plane == Plane::ONE_SIDED && gate.has_value()) {
    throw ConfigError(gate->plane_missing ? ErrorCode::PLANE_UNSUPPORTED : ErrorCode::REGISTER_CONFIG,
                      "register one-sided plane unsupported: " + gate->reason);
  }
  if (options.plane == Plane::AUTO) {
    if (!gate.has_value()) {
      Logger::get().info("register {}: the one-sided plane", name);
    } else {
      Logger::get().info("register {}: the message plane ({})", name, gate->reason);
    }
  }

  // The first register of an instance with a backend installs the engine's routine.
  if (m_registers.empty() && m_backend != nullptr) {
    register_action();
  }

  // The word index is consumed in creation order, which every node walks identically. One node's word `w` is then
  // the same register as its peers' word `w`, without an agreement round.
  const std::size_t word = one_sided ? m_next_word++ : 0;

  // A CLIENT never serves, so its value slot holds no bytes: `answered_without_executing` returns before it touches
  // them. The exactly-once entries are per (client, register) and created when first served (\see m_replies). A new
  // register therefore allocates none, and a one-sided register, which the message plane never serves, has none.
  const bool serves = m_local_role != system::Role::CLIENT;
  m_registers.emplace(id,
                      RegisterInfo{.name = name,
                                   .value_size = value_size,
                                   .options = options,
                                   .one_sided = one_sided,
                                   .word_index = word,
                                   .value_slot = std::vector<std::uint8_t>(serves ? value_size : 0, 0),
                                   .open_batch_generation = 0,
                                   .asked_at = std::vector<async::SteadyTime>(replicas(), async::NEVER),
                                   .struck_at = std::vector<async::SteadyTime>(replicas(), async::NEVER)});
  m_register_index.emplace(
      std::ranges::lower_bound(m_register_index, id, {}, &std::pair<std::uint16_t, RegisterInfo *>::first), id,
      &m_registers.at(id));  // sorted by id: find_register bisects
  return id;
}

std::optional<Engine::GateFailure> Engine::one_sided_gate(std::size_t value_size) const {
  // The shape first, the hardware second: the word-size gate holds on every host, so it is the useful diagnostic on
  // a machine with no RDMA at all.
  if (value_size != sizeof(std::uint64_t)) {
    return GateFailure{.reason = "one-sided registers are exactly one 8-byte word", .plane_missing = false};
  }

  if (m_backend == nullptr || m_one_sided == nullptr) {
    return GateFailure{.reason = "the backend has no one-sided plane", .plane_missing = true};
  }
  if (!m_one_sided->supported() || !m_cluster.local().interface().is_rdma_atomic_supported()) {
    return GateFailure{.reason = "local NIC lacks one-sided atomics", .plane_missing = true};
  }
  if (m_next_word >= m_one_sided->words()) {
    return GateFailure{.reason = "atomic word region exhausted", .plane_missing = false};
  }

  // A replica remote is gated on the word count it advertised, never on its capability flag. Every post is bounded
  // against the advertised count, and a gate on the flag could let two nodes resolve differently. A CLIENT remote
  // hosts no word, advertises 0 by its role, and is not consulted.
  const bool uncovered = std::ranges::any_of(m_replica_to_member, [this](std::size_t member) {
    const auto *remote = m_member_to_remote[member];
    return remote != nullptr
        && m_next_word >= m_one_sided->remote_words(net::Position{static_cast<std::uint16_t>(member)});
  });
  if (uncovered) {
    return GateFailure{.reason = "a remote's advertised atomic plane does not cover this register's word",
                       .plane_missing = false};
  }
  return std::nullopt;
}

Plane Engine::plane_of(std::uint16_t reg_id) const {
  return register_of(reg_id).one_sided ? Plane::ONE_SIDED : Plane::MESSAGE;
}

/**
 * `create()` calls it for the first register of an instance with a backend. The table offers the routine the frames
 * of the register header's tag only, so the condition is the size gate alone.
 */
void Engine::register_action() {
  m_actions.register_receive_raw(
      meta::tag_of<RegisterHeader>(), meta::type_name<RegisterHeader>(),
      [](net::Position, const net::Frame<> &frame) {
        // The size is checked before any `get<RegisterHeader>()`: a backend hands out exactly the bytes that
        // arrived, and the accessor throws on a packet shorter than the header.
        const auto &packet = frame.packet();
        return packet.size() >= packet.header_bytes() + sizeof(RegisterHeader);
      },
      [this](net::Position, net::Frame<> &frame) { handle(frame); });
}

Engine::BatchState *Engine::batch_for_reply(const RegisterHeader &header) {
  // The op id carries the batch's index in its low bits (\see with_batch_index), so a reply costs one read of the
  // table, not a scan of it. The batch at the index must still be the one the op id names: an ended batch's op id, or
  // one whose index a later batch took, names nothing.
  BatchState &batch = m_batch_states[batch_index_of(header.op_id)];
  if (batch.generation == 0 || batch.op_id != header.op_id) {
    ++m_stale_replies;  // a batch that ended, or never ours
    return nullptr;
  }
  if (!batch.active || header.reg_id != batch.reg_id) {
    ++m_stale_replies;  // a batch that completed (late replies fail its active gate), or a reply about another register
    return nullptr;
  }
  return &batch;
}

void Engine::handle(net::Frame<> &frame) {
  const auto &header = frame.get<RegisterHeader>();

  // A frame of any kind from a replica shows it alive: its silence clock restarts, and the engine's own mark on it,
  // if any, is cleared. A liveness probe names no register, so both probe kinds are handled here, before the
  // register lookup that would drop their id 0. Every node that has the routine answers a PROBE, and the engine that
  // asked takes the PROBE_ACK as the replica's return.
  if (header.type == MsgType::PROBE_ACK) {
    note_probe_answer(frame.sender());
    return;
  }
  (void) note_alive(frame.sender());
  if (header.type == MsgType::PROBE) {
    send_to(frame.sender(), MsgType::PROBE_ACK, 0, 0, 0, {});
    return;
  }

  RegisterInfo *const found = find_register(header.reg_id);
  if (found == nullptr) {
    ++m_unknown_register;  // a register this node never created: dropped, not a throw out of the loop
    return;
  }
  RegisterInfo &reg = *found;
  if (refuse_mismatched_request(frame, header, reg)) {
    return;
  }

  // The body must be as long as the kind says, and inside the packet.
  const std::size_t body_bytes = body_bytes_of(header.type, reg);
  if (header.value_bytes != body_bytes) {
    // A reply of another size to a batch this node waits for names a replica whose register has another size. The
    // batch fails at once (\see Mismatch) instead of waiting for a quorum it cannot reach. Anything else of the
    // wrong size is garbage and is dropped.
    if (header.type == MsgType::READ_REPLY || header.type == MsgType::CAS_REPLY) {
      fail_batch_by_mismatch(header, frame.sender(), header.value_bytes);
    }
    return;
  }
  const std::size_t body_offset = frame.packet().header_bytes() + sizeof(RegisterHeader);
  if (body_bytes != 0 && body_offset + header.value_bytes > frame.packet().size()) {
    return;  // truncated: dropped (a frame is exactly as long as its header says, so only garbage gets here)
  }

  const std::span<const std::uint8_t> value{frame.buffer().data() + body_offset, header.value_bytes};
  switch (header.type) {
    case MsgType::READ:
    case MsgType::WRITE:
    case MsgType::CAS: serve_primitive(frame, header, reg, value); break;
    case MsgType::ERROR: fail_batch_by_mismatch(header, frame.sender(), header.detail); break;
    case MsgType::READ_REPLY:
    case MsgType::WRITE_ACK:
    case MsgType::CAS_REPLY: take_reply(frame, header, reg, value); break;
    case MsgType::PROBE:
    case MsgType::PROBE_ACK: break;  // handled above the lookup: a probe names no register
  }
}

bool Engine::refuse_mismatched_request(const net::Frame<> &frame, const RegisterHeader &header,
                                       const RegisterInfo &reg) {
  const bool is_request = header.type == MsgType::READ || header.type == MsgType::WRITE || header.type == MsgType::CAS;
  if (!is_request) {
    return false;
  }

  const std::uint8_t our_plane = reg.one_sided ? ONE_SIDED_PLANE_BYTE : MESSAGE_PLANE_BYTE;
  const bool size_mismatch = (header.type == MsgType::WRITE && header.value_bytes != reg.value_size)
      || (header.type == MsgType::CAS && header.value_bytes != cas_payload_bytes(reg.value_size));
  if (header.plane == our_plane && !size_mismatch) {
    return false;
  }

  if (m_local_role != system::Role::CLIENT) {
    send_to(frame.sender(), MsgType::ERROR, header.reg_id, header.op_id, reg.value_size, {});
  }
  return true;
}

/**
 * The switch has no default on purpose: `-Werror=switch` then forces a new kind to declare its body length here, as
 * it must in the dispatch of `handle()`. A kind off the enum is garbage on the wire: it carries nothing, and the
 * dispatch has no case for it.
 */
std::size_t Engine::body_bytes_of(MsgType type, const RegisterInfo &reg) {
  switch (type) {
    case MsgType::READ:
    case MsgType::WRITE_ACK:
    case MsgType::ERROR:
    case MsgType::PROBE:
    case MsgType::PROBE_ACK: return 0;  // carry nothing
    case MsgType::READ_REPLY:
    case MsgType::WRITE:
    case MsgType::CAS_REPLY: return reg.value_size;
    case MsgType::CAS: return cas_payload_bytes(reg.value_size);  // expected || desired
  }
  return 0;
}

void Engine::fail_batch_by_mismatch(const RegisterHeader &header, net::Position sender, std::size_t their_size) {
  BatchState *batch = batch_for_reply(header);
  if (batch == nullptr) {
    return;
  }
  if (!posted_to(*batch, sender)) {
    ++m_stale_replies;
    return;
  }
  batch->mismatch = Mismatch{.replica = sender, .their_size = their_size, .their_plane = header.plane};
  if (batch->awaiting) {
    complete_batch(*batch, Outcome::FAILED);
  }
}

void Engine::take_reply(const net::Frame<> &frame, const RegisterHeader &header, const RegisterInfo &reg,
                        std::span<const std::uint8_t> value) {
  BatchState *batch = batch_for_reply(header);
  if (batch == nullptr) {
    return;  // stale reply to a finished batch, counted
  }

  // The sender resolves to its member rank, and the vote tables are indexed by replica rank. A reply from a member
  // that hosts no replica is dropped: only replicas serve, so only replicas answer.
  const std::size_t rank = m_member_to_replica[member_rank_of(frame.sender())];
  if (rank == NO_REPLICA) {
    return;
  }

  // The replica keys its replay decision on (op_id, reg_id) and never on the kind of the request, so a replayed
  // answer is whatever kind the cached op was. The client matches the kind of the reply against the kind it posted,
  // or a CAS_REPLY could satisfy a READ.
  const BatchState::Op posted = batch->ops[rank];
  const bool matches = (header.type == MsgType::READ_REPLY && posted == BatchState::Op::READ)
      || (header.type == MsgType::WRITE_ACK && posted == BatchState::Op::WRITE)
      || (header.type == MsgType::CAS_REPLY && posted == BatchState::Op::CAS);
  if (!matches || rank_succeeded(*batch, rank)) {
    return;
  }

  if (header.type != MsgType::WRITE_ACK) {
    std::ranges::copy(value, batch->results.begin() + static_cast<std::ptrdiff_t>(rank * reg.value_size));
  }
  if (!batch->retransmitted[rank] && batch->first_sent[rank] != async::NEVER) {
    sample_round_trip(rank, batch->first_sent[rank]);  // Karn's rule: a reply to a request sent once
  }
  mark_succeeded(*batch, rank);
  check_completion(*batch);  // may end the batch: nothing after this touches it
}

void Engine::serve_primitive(net::Frame<> &frame, const RegisterHeader &header, RegisterInfo &reg,
                             std::span<const std::uint8_t> value) {
  if (answered_without_executing(frame, header, reg)) {
    return;
  }
  execute_primitive(frame, header, reg, value);
}

bool Engine::answered_without_executing(net::Frame<> &frame, const RegisterHeader &header, const RegisterInfo &reg) {
  // A CLIENT never serves: it hosts no value slot and no reply cache. The routine is still registered on a client,
  // which needs the half of `handle()` that takes the replies. A request that reaches one is a misdirected fan-out or
  // garbage carrying the tag. It is dropped here rather than answered from state that does not exist.
  if (m_local_role == system::Role::CLIENT) {
    return true;
  }

  // A one-sided register's state is its atomic word. Serving message primitives would create a second copy that
  // diverges from it.
  if (reg.one_sided) {
    return true;
  }

  // One entry per (client, register): with several batches in flight a client may have an unanswered op on each of
  // its registers, and every one of them may be retransmitted. The first WRITE or CAS served for the pair creates the
  // entry. A READ is never cached (\see execute_primitive).
  const auto cache_entry = m_replies.find(reply_key(frame.sender(), header.reg_id));
  if (cache_entry != m_replies.end()) {
    const ReplyCache &cache = cache_entry->second;
    switch (cache.check(header.op_id, header.reg_id)) {
      case ReplayVerdict::DROP: return true;
      case ReplayVerdict::REPLAY:
        // A retransmission: resend what the first execution answered, and never execute again. A CAS is not
        // idempotent, and a WRITE replayed after a later write would bring back the overwritten value.
        send_to(frame.sender(), cache.type(), header.reg_id, header.op_id, cache.detail(), cache.value());
        return true;
      case ReplayVerdict::EXECUTE: break;
    }
  }
  return false;
}

void Engine::execute_primitive(net::Frame<> &frame, const RegisterHeader &header, RegisterInfo &reg,
                               std::span<const std::uint8_t> value) {
  // Execute, cache, reply, in that order. The reply is sent from the cache, so the two can never disagree, and a
  // send that throws leaves the cache ready for the client's retransmission.
  //
  // A READ is the exception and bypasses the cache. A read is idempotent, and a read executed again returns a
  // fresher snapshot, still a legal one. Caching it would copy the full value slot into the entry on the hottest path.
  // It would also retire the client's previous WRITE or CAS reply, which a late retransmission may still ask for. The
  // ordering rule holds without it: after a read (op n+1, not stored) the entry still holds op n. A retransmitted
  // op n equals the cached id and replays. A retransmitted read n+1 is above it and executes again.
  switch (header.type) {
    case MsgType::READ:
      send_to(frame.sender(), MsgType::READ_REPLY, header.reg_id, header.op_id, 0, reg.value_slot);
      return;

    case MsgType::WRITE: {
      std::ranges::copy(value, reg.value_slot.begin());
      ReplyCache &cache = m_replies[reply_key(frame.sender(), header.reg_id)];
      cache.store(header.op_id, header.reg_id, MsgType::WRITE_ACK, 0, {});
      send_to(frame.sender(), cache.type(), header.reg_id, header.op_id, cache.detail(), cache.value());
      return;
    }

    case MsgType::CAS: {
      const auto expected = value.first(reg.value_size);
      const auto desired = value.subspan(reg.value_size);
      const bool swapped = std::ranges::equal(expected, reg.value_slot);
      // Cache the bytes held before any swap: a CAS_REPLY reports what was there.
      ReplyCache &cache = m_replies[reply_key(frame.sender(), header.reg_id)];
      cache.store(header.op_id, header.reg_id, MsgType::CAS_REPLY, swapped ? 1 : 0, reg.value_slot);
      if (swapped) {
        std::ranges::copy(desired, reg.value_slot.begin());
      }
      send_to(frame.sender(), cache.type(), header.reg_id, header.op_id, cache.detail(), cache.value());
      return;
    }

    case MsgType::READ_REPLY:
    case MsgType::WRITE_ACK:
    case MsgType::CAS_REPLY:
    case MsgType::ERROR:
    case MsgType::PROBE:
    case MsgType::PROBE_ACK:
      // Unreachable: `handle()` dispatches only the request kinds here. They are listed, not caught by a default,
      // so that `-Werror=switch` forces a new message kind to declare what the replica does with it.
      return;
  }
}

void Engine::send_to(net::Position peer, MsgType type, std::uint16_t reg_id, std::uint64_t op_id, std::uint64_t detail,
                     std::span<const std::uint8_t> value) {
  auto packet = m_backend->create_packet(peer, sizeof(RegisterHeader) + value.size());
  net::frame_header(packet).set_tag(meta::tag_of<RegisterHeader>());

  auto &header = packet.get_body<RegisterHeader>();
  header = RegisterHeader{};
  header.type = type;
  if (const RegisterInfo *const reg = find_register(reg_id); reg != nullptr) {
    // The plane this node's register lives on. A probe names no register and keeps the default.
    header.plane = reg->one_sided ? ONE_SIDED_PLANE_BYTE : MESSAGE_PLANE_BYTE;
  }
  header.reg_id = reg_id;
  header.value_bytes = static_cast<std::uint16_t>(value.size());
  header.op_id = op_id;
  header.detail = detail;

  if (!value.empty()) {
    std::memcpy(packet.buffer().data() + packet.header_bytes() + sizeof(RegisterHeader), value.data(), value.size());
  }
  m_backend->send(peer, packet);
}

// --- primitive batches -----------------------------------------------------

std::uint64_t Engine::begin_batch(std::uint16_t reg_id) {
  if (m_free_batch_indices.empty()) {
    throw LogicError(ErrorCode::BATCH_STATE,
                     fmt::format("register batches: {} already in flight", MAX_BATCHES_IN_FLIGHT));
  }

  // One batch in flight per register. The replica's exactly-once entry is per (client, register) and holds the
  // newest op. A second batch on the register would turn the first's lost reply into a stale duplicate, which the
  // replica drops for good. A batch on a second register pipelines.
  RegisterInfo &reg = register_of(reg_id);
  if (reg.open_batch_generation != 0) {
    throw LogicError(ErrorCode::REGISTER_USE,
                     "register " + reg.name + ": one batch in flight per register; a second register pipelines");
  }

  // The batch takes a free index, and the state at that index. The state's vectors keep their capacity from the
  // index's previous batch, so nothing is allocated here. The generation is the counter, incremented first, above the
  // index's bits. The first batch is therefore generation 64, and 0 stays the value no batch has: a handle that was
  // moved from carries it.
  const std::size_t batch_index = m_free_batch_indices.back();
  m_free_batch_indices.pop_back();
  const std::uint64_t generation = with_batch_index(++m_batch_generation, batch_index);
  reg.open_batch_generation = generation;

  // Stamp the batch: its register and its two ids.
  BatchState &batch = m_batch_states[batch_index];
  batch.active = true;
  batch.generation = generation;
  batch.reg_id = reg_id;
  batch.reg = &reg;
  batch.op_id = with_batch_index(m_next_op_id++, batch_index);  // the reply's intake finds the batch by these low bits
  batch.one_sided = reg.one_sided;
  batch.batch_index = batch_index;

  // Empty the per-rank tables: the operations, their operands and results, the landing slots.
  batch.ops.assign(replicas(), BatchState::Op::NONE);
  batch.operands.assign(replicas() * cas_payload_bytes(reg.value_size), 0);
  batch.results.assign(replicas() * reg.value_size, 0);
  batch.landing_slots.assign(replicas(), NO_LANDING_SLOT);

  // Reset the retransmission's record.
  batch.first_sent.assign(replicas(), async::NEVER);
  batch.retransmitted.assign(replicas(), false);
  batch.retransmissions.assign(replicas(), 0);
  batch.retransmit_rounds = 0;

  // Reset the counts and the votes.
  batch.queued = 0;
  batch.ok_mask = 0;
  batch.ok_count = 0;
  batch.posted = 0;
  batch.resolved = 0;
  batch.mismatch.reset();

  // Reset the await and its outcome.
  batch.awaiting = false;
  batch.required_successes = 0;
  batch.done = false;
  batch.ok = false;
  batch.lost_quorum = false;
  batch.unreachable.reset();
  batch.on_complete = nullptr;
  return generation;
}

Engine::BatchState &Engine::batch_of(std::uint64_t generation) {
  // The const overload holds the one body. Casting its result back is safe: this overload runs on an engine that is
  // not const, so the batch it returns is not const either.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  return const_cast<BatchState &>(std::as_const(*this).batch_of(generation));
}

/**
 * The state at the index is the handle's batch only while the generations agree: an ended batch leaves its state at
 * 0, and a later batch stamps its own. A handle of another batch, or one that was moved from (generation 0), is stale
 * whether or not a batch is open. The message says so, and does not blame the engine's state for the caller's handle.
 */
const Engine::BatchState &Engine::batch_of(std::uint64_t generation) const {
  const BatchState &batch = m_batch_states[batch_index_of(generation)];
  if (generation == 0 || batch.generation != generation) {
    throw LogicError(ErrorCode::BATCH_STATE, "register batch handle is stale");
  }
  return batch;
}

Engine::RegisterInfo *Engine::find_register(std::uint16_t reg_id) noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the const overload's body, as in batch_of
  return const_cast<RegisterInfo *>(std::as_const(*this).find_register(reg_id));
}

const Engine::RegisterInfo *Engine::find_register(std::uint16_t reg_id) const noexcept {
  const auto it =
      std::ranges::lower_bound(m_register_index, reg_id, {}, &std::pair<std::uint16_t, RegisterInfo *>::first);
  return it != m_register_index.end() && it->first == reg_id ? it->second : nullptr;
}

Engine::RegisterInfo &Engine::register_of(std::uint16_t reg_id) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): the const overload's body, as in batch_of
  return const_cast<RegisterInfo &>(std::as_const(*this).register_of(reg_id));
}

const Engine::RegisterInfo &Engine::register_of(std::uint16_t reg_id) const {
  const RegisterInfo *const reg = find_register(reg_id);
  if (reg == nullptr) {
    throw LogicError(ErrorCode::REGISTER_USE, "register id names no register");
  }
  return *reg;
}

Engine::BatchState &Engine::open_batch(std::uint64_t generation) {
  BatchState &batch = batch_of(generation);
  if (!batch.active) {
    // The handle's own batch, which is over: closed, not stale.
    throw LogicError(ErrorCode::BATCH_STATE, "register batch is closed: it completed or was abandoned");
  }
  return batch;
}

void Engine::check_batch_rank(std::size_t rank) const {
  if (rank >= replicas()) {
    throw LogicError(ErrorCode::BATCH_STATE, "register batch rank out of range");
  }
}

Engine::RegisterInfo &Engine::claim_batch_rank(BatchState &batch, std::size_t rank, BatchState::Op operation) {
  check_batch_rank(rank);
  if (batch.awaiting) {
    throw LogicError(ErrorCode::BATCH_STATE, "register batch is issued: it takes no more operations");
  }
  if (batch.ops[rank] != BatchState::Op::NONE) {
    throw LogicError(ErrorCode::BATCH_STATE, "register batch already has an operation for this rank");
  }

  batch.ops[rank] = operation;
  ++batch.queued;
  return *batch.reg;
}

void Engine::mark_succeeded(BatchState &batch, std::size_t rank) {
  const std::uint64_t bit = rank_bit(rank);
  if ((batch.ok_mask & bit) == 0) {
    batch.ok_mask |= bit;
    ++batch.ok_count;
  }
}

void Engine::batch_read(std::uint64_t generation, std::size_t rank) {
  BatchState &batch = open_batch(generation);
  auto &reg = claim_batch_rank(batch, rank, BatchState::Op::READ);
  if (!reg.one_sided && replica_remote(rank) == nullptr) {
    // A message-plane operation on this node's own rank: the value slot is here, so it executes at once.
    std::ranges::copy(reg.value_slot, batch.results.begin() + static_cast<std::ptrdiff_t>(rank * reg.value_size));
    mark_succeeded(batch, rank);
  }
}

void Engine::batch_write(std::uint64_t generation, std::size_t rank, const void *value) {
  BatchState &batch = open_batch(generation);
  auto &reg = claim_batch_rank(batch, rank, BatchState::Op::WRITE);
  const auto *bytes = static_cast<const std::uint8_t *>(value);
  std::copy_n(bytes, reg.value_size,
              batch.operands.begin() + static_cast<std::ptrdiff_t>(operands_offset(rank, reg.value_size)));
  if (!reg.one_sided && replica_remote(rank) == nullptr) {
    std::copy_n(bytes, reg.value_size, reg.value_slot.begin());
    mark_succeeded(batch, rank);
  }
}

void Engine::batch_cas(std::uint64_t generation, std::size_t rank, const void *expected, const void *desired) {
  BatchState &batch = open_batch(generation);
  auto &reg = claim_batch_rank(batch, rank, BatchState::Op::CAS);
  if (!reg.one_sided && cas_payload_bytes(reg.value_size) > MAX_VALUE_SIZE) {
    batch.ops[rank] = BatchState::Op::NONE;  // undo the claim
    --batch.queued;  // and its count, or a caught throw would let await() pass the queued gate and hang
    throw ConfigError(
        ErrorCode::PAYLOAD_TOO_LARGE,
        fmt::format("register cas payload exceeds the packet budget (max {}-byte values)", MAX_VALUE_SIZE / 2));
  }

  const auto base = batch.operands.begin() + static_cast<std::ptrdiff_t>(operands_offset(rank, reg.value_size));
  std::copy_n(static_cast<const std::uint8_t *>(expected), reg.value_size, base);
  std::copy_n(static_cast<const std::uint8_t *>(desired), reg.value_size,
              base + static_cast<std::ptrdiff_t>(reg.value_size));

  if (!reg.one_sided && replica_remote(rank) == nullptr) {
    // This node's own rank: the CAS of `execute_primitive`, without the wire.
    const std::span<const std::uint8_t> expected_bytes{&*base, reg.value_size};
    std::ranges::copy(reg.value_slot, batch.results.begin() + static_cast<std::ptrdiff_t>(rank * reg.value_size));
    if (std::ranges::equal(expected_bytes, reg.value_slot)) {
      std::copy_n(base + static_cast<std::ptrdiff_t>(reg.value_size), reg.value_size, reg.value_slot.begin());
    }
    mark_succeeded(batch, rank);
  }
}

bool Engine::succeeded(std::uint64_t generation, std::size_t rank) const {
  const BatchState &batch = batch_of(generation);
  check_batch_rank(rank);
  return rank_succeeded(batch, rank);
}

void Engine::batch_value(std::uint64_t generation, std::size_t rank, void *out) const {
  const BatchState &batch = batch_of(generation);
  check_batch_rank(rank);
  const RegisterInfo &reg = *batch.reg;
  std::memcpy(out, batch.results.data() + (rank * reg.value_size), reg.value_size);
}

std::optional<Engine::Mismatch> Engine::batch_mismatch(std::uint64_t generation) const {
  return batch_of(generation).mismatch;
}

void Engine::end_batch(std::uint64_t generation) noexcept {
  if (generation == 0) {
    return;  // a moved-from handle's sentinel: nothing to forget
  }
  BatchState &batch = m_batch_states[batch_index_of(generation)];
  if (batch.generation != generation) {
    return;
  }

  try {
    close_batch(batch);
  } catch (...) {  // NOLINT(bugprone-empty-catch): a timer's stop from another thread posts; nothing here may throw out
                   // of a destructor
  }

  // A one-sided post still in flight stays in flight, and its completion names a landing slot no batch in use holds.
  // The backend's drain recognises an operation nobody owns and frees the landing slot instead of voting with it. A
  // late reply finds no batch in use for its op id and is counted as stale. The batch's index is free from here
  // (generation 0), and its state's vectors keep their capacity for the next batch.
  batch.generation = 0;
  batch.active = false;
  m_free_batch_indices.push_back(batch.batch_index);
}

std::optional<std::size_t> Engine::needs_unreachable(const BatchState &batch) const {
  std::size_t possible = batch.ok_count;
  std::optional<std::size_t> dead;
  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    if (batch.ops[rank] == BatchState::Op::NONE || rank_succeeded(batch, rank)) {
      continue;
    }
    if (is_dead(rank, batch.one_sided ? Plane::ONE_SIDED : Plane::MESSAGE)) {
      if (!dead.has_value()) {
        dead = rank;
      }
    } else {
      ++possible;
    }
  }

  return possible < batch.required_successes ? dead : std::nullopt;
}

bool Engine::posted_to(const BatchState &batch, net::Position sender) const {
  const std::size_t rank = m_member_to_replica[member_rank_of(sender)];
  return rank != NO_REPLICA && batch.ops[rank] != BatchState::Op::NONE && !rank_succeeded(batch, rank);
}

void Engine::send_batch_pending(BatchState &batch, RegisterInfo &reg) {
  const async::SteadyTime now = std::chrono::steady_clock::now();
  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    if (batch.ops[rank] == BatchState::Op::NONE || rank_succeeded(batch, rank) || replica_remote(rank) == nullptr
        || is_dead(rank, Plane::MESSAGE)) {
      continue;  // nothing is sent to a replica marked unreachable
    }
    const net::Position target = replica_position(rank);
    const auto *base = batch.operands.data() + operands_offset(rank, reg.value_size);

    // The first send starts the round trip. A later send is a retransmission, whose reply gives no sample (Karn's
    // rule).
    if (batch.first_sent[rank] == async::NEVER) {
      batch.first_sent[rank] = now;
    } else {
      batch.retransmitted[rank] = true;
      ++batch.retransmissions[rank];
    }

    // The register's silence clock for the rank starts at the first request sent since the rank's last frame, a
    // first send or a retransmission alike. A request older than that frame counts as answered, so this send starts
    // the clock anew.
    if (reg.asked_at[rank] == async::NEVER || reg.asked_at[rank] <= m_last_frame[rank]) {
      reg.asked_at[rank] = now;
    }

    switch (batch.ops[rank]) {
      case BatchState::Op::READ: send_to(target, MsgType::READ, batch.reg_id, batch.op_id, 0, {}); break;
      case BatchState::Op::WRITE:
        send_to(target, MsgType::WRITE, batch.reg_id, batch.op_id, 0, {base, reg.value_size});
        break;
      case BatchState::Op::CAS:
        send_to(target, MsgType::CAS, batch.reg_id, batch.op_id, 0, {base, cas_payload_bytes(reg.value_size)});
        break;
      case BatchState::Op::NONE: break;
    }
  }
}

void Engine::stop_batch_timers(BatchState &batch) {
  if (std::optional<async::TimerHandle> &deadline = m_deadlines[batch.batch_index]; deadline.has_value()) {
    deadline->stop();
  }
  if (std::optional<async::TimerHandle> &retransmit = m_retransmits[batch.batch_index]; retransmit.has_value()) {
    retransmit->stop();
  }
}

void Engine::arm_batch_timers(BatchState &batch, const RegisterInfo &reg,
                              std::optional<std::chrono::milliseconds> timeout) {
  // A pair of the loop's timers per batch index, created when the index is first awaited on and armed again for each
  // later batch. A timer entry lives for the instance's life, so the batches take two entries per index at most. The
  // policy is LOW_POWER: the frame that answers wakes the loop through the backend's descriptor, and neither a
  // retransmission nor a deadline needs more precision than that.
  const std::size_t batch_index = batch.batch_index;
  if (timeout.has_value()) {
    std::optional<async::TimerHandle> &deadline = m_deadlines[batch_index];
    if (!deadline.has_value()) {
      deadline = m_loop.timeout(*timeout, async::Policy::LOW_POWER, [this, batch_index] { on_deadline(batch_index); });
    } else {
      deadline->arm(*timeout);
    }
  }

  if (!reg.one_sided) {  // the message plane retransmits; the one-sided plane never reposts
    // The interval measured from the round trips, or the ceiling before a sample.
    const auto interval = std::chrono::duration_cast<async::Duration>(retransmit_interval(batch.reg_id));
    std::optional<async::TimerHandle> &retransmit = m_retransmits[batch_index];
    if (!retransmit.has_value()) {
      retransmit = m_loop.cron(interval, async::Policy::LOW_POWER, [this, batch_index] { on_retransmit(batch_index); });
    } else {
      retransmit->arm(interval);
    }
  }
}

void Engine::close_batch(BatchState &batch) {
  if (!batch.active) {
    return;  // closed already (a completed batch's handle ending: nothing to stop or release twice)
  }
  if (batch.awaiting) {
    stop_batch_timers(batch);
  }
  batch.awaiting = false;
  batch.active = false;

  // The register takes its next batch from here. A completed batch's handle that ends later finds the next batch's
  // generation in `open_batch_generation` and leaves it.
  if (batch.reg != nullptr && batch.reg->open_batch_generation == batch.generation) {
    batch.reg->open_batch_generation = 0;
  }
}

void Engine::complete_batch(BatchState &batch, Outcome outcome) {
  const bool succeeded = outcome == Outcome::SUCCEEDED;
  if (batch.done) {
    return;
  }
  batch.done = true;
  batch.ok = succeeded;
  close_batch(batch);

  // The callback runs last and may end the batch, by destroying its handle: `batch` is not touched after it.
  const std::function<void(bool)> on_complete = std::move(batch.on_complete);
  batch.on_complete = nullptr;
  if (on_complete) {
    on_complete(succeeded);
  }
}

void Engine::check_completion(BatchState &batch) {
  if (!batch.awaiting) {
    return;
  }
  if (batch.ok_count >= batch.required_successes) {
    complete_batch(batch, Outcome::SUCCEEDED);
    return;
  }
  if (batch.one_sided && batch.resolved >= batch.posted) {
    // Every posted operation resolved without the quorum. Nothing more is coming, so this is a fault (dead
    // replicas), not a slow round.
    batch.lost_quorum = true;
    complete_batch(batch, Outcome::FAILED);
    return;
  }
  if (m_backend == nullptr) {
    // Single node: every operation was served inline, there is nothing to wait for.
    complete_batch(batch, Outcome::FAILED);
  }
}

void Engine::on_deadline(std::size_t batch_index) {
  BatchState &batch = m_batch_states[batch_index];  // the index's timers belong to its batch (stopped when it closes)
  if (batch.generation == 0 || !batch.awaiting) {
    return;
  }
  complete_batch(batch, Outcome::FAILED);  // a late reply fails the active gate from here
}

void Engine::on_retransmit(std::size_t batch_index) {
  BatchState &batch = m_batch_states[batch_index];
  if (batch.generation == 0 || !batch.awaiting || batch.one_sided) {
    return;
  }

  RegisterInfo &reg = *batch.reg;
  check_silence(reg);  // the give-up, then the batch re-evaluated like any other dead rank
  if (const auto dead = needs_unreachable(batch); dead.has_value()) {
    // A replica was marked unreachable since the batch was issued: by an RDMA completion, by the application or by
    // the give-up above. The batch fails at this tick instead of retransmitting to its deadline.
    batch.lost_quorum = true;
    batch.unreachable = dead;
    complete_batch(batch, Outcome::FAILED);
    return;
  }

  try {
    send_batch_pending(batch, reg);  // exactly-once: replicas replay, never re-execute
  } catch (...) {
    // A send that throws ends the batch, as it ends the blocking await. The throw leaves the loop through the timer.
    close_batch(batch);
    throw;
  }

  // The next tick: the estimate doubled per retransmission, up to the ceiling.
  ++batch.retransmit_rounds;
  std::optional<async::TimerHandle> &retransmit = m_retransmits[batch_index];
  assert(retransmit.has_value() && "this tick is that timer's");
  retransmit->arm(std::chrono::duration_cast<async::Duration>(backed_off_interval(batch, reg)));
}

std::chrono::nanoseconds Engine::backed_off_interval(const BatchState &batch, const RegisterInfo &reg) const {
  const auto ceiling = std::chrono::duration_cast<std::chrono::nanoseconds>(reg.options.retransmit);
  std::chrono::nanoseconds interval = retransmit_interval(batch.reg_id);
  for (std::size_t round = 0; round < batch.retransmit_rounds && interval < ceiling; ++round) {
    interval = std::min(interval * 2, ceiling);
  }
  return interval;
}

std::optional<std::chrono::nanoseconds> Engine::round_trip(std::size_t rank) const {
  check_batch_rank(rank);
  return m_round_trips[rank].srtt;
}

std::chrono::nanoseconds Engine::retransmit_interval(std::uint16_t reg_id) const {
  const RegisterInfo &reg = register_of(reg_id);
  const auto ceiling = std::chrono::duration_cast<std::chrono::nanoseconds>(reg.options.retransmit);
  const auto floor = std::chrono::duration_cast<std::chrono::nanoseconds>(reg.options.retransmit_floor);

  std::optional<std::chrono::nanoseconds> slowest;
  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    const RoundTrip &estimate = m_round_trips[rank];
    if (replica_remote(rank) == nullptr || is_dead(rank, Plane::MESSAGE) || !estimate.srtt.has_value()) {
      continue;  // self answers at queue time; a dead rank is not waited for; no sample, no say
    }
    const std::chrono::nanoseconds candidate = *estimate.srtt + (INTERVAL_VARIANCE_MULTIPLE * estimate.rttvar);
    slowest = slowest.has_value() ? std::max(*slowest, candidate) : candidate;
  }
  if (!slowest.has_value()) {
    return ceiling;
  }
  return std::clamp(*slowest, floor, ceiling);
}

bool Engine::marked_by_engine(std::size_t rank) const {
  check_batch_rank(rank);
  return m_engine_marks[rank];
}

bool Engine::is_dead(std::size_t rank, Plane plane) const {
  const system::RemoteSystem *remote = replica_remote(rank);
  return remote != nullptr && (!remote->reachable() || (plane == Plane::ONE_SIDED && m_retired[rank]));
}

void Engine::sample_round_trip(std::size_t rank, async::SteadyTime sent) {
  // Jacobson's estimator: the first sample seeds both, the next ones move the variance by a quarter and the mean by
  // an eighth.
  const auto sample = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - sent);
  RoundTrip &estimate = m_round_trips[rank];
  if (!estimate.srtt.has_value()) {
    estimate.srtt = sample;
    estimate.rttvar = sample / RTTVAR_FIRST_SAMPLE_DIVISOR;
    return;
  }

  const std::chrono::nanoseconds deviation =
      sample > *estimate.srtt ? sample - *estimate.srtt : *estimate.srtt - sample;
  estimate.rttvar = (estimate.rttvar * RTTVAR_WEIGHT_KEPT + deviation) / RTTVAR_WEIGHT_TOTAL;
  estimate.srtt = (*estimate.srtt * SRTT_WEIGHT_KEPT + sample) / SRTT_WEIGHT_TOTAL;
}

void Engine::check_silence(RegisterInfo &reg) {
  // The bound is a time, `give_up_after` ceilings, however many retransmissions the measured interval fitted into
  // it. A count of retransmissions would depend on that interval. At the floor of 200 us the first few of a batch
  // are sent within a millisecond, before the back-off doubles them up to the ceiling. A live replica on a slow host
  // can be slower than that.
  //
  // A rank is given up at the second strike. After a stall of this node's own loop, the first event runs before
  // the poll that delivers the frames waiting in the socket. One strike may therefore be this node's silence. The
  // second strike counts only a ceiling after the first, and no iteration goes that long without its poll. Two
  // events with no poll between them, such as two batches issued back to back, are therefore one strike.
  const async::SteadyTime now = std::chrono::steady_clock::now();
  const auto ceiling = std::chrono::duration_cast<std::chrono::nanoseconds>(reg.options.retransmit);
  const auto bound = ceiling * static_cast<long>(reg.options.give_up_after);

  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    const bool outstanding = reg.asked_at[rank] != async::NEVER && reg.asked_at[rank] > m_last_frame[rank];
    if (!outstanding || replica_remote(rank) == nullptr || is_dead(rank, Plane::MESSAGE)) {
      reg.struck_at[rank] = async::NEVER;  // answered, never asked, or dead already: no strike stands
      continue;
    }
    const std::chrono::nanoseconds silence = now - reg.asked_at[rank];
    if (silence < bound) {
      reg.struck_at[rank] = async::NEVER;
      continue;
    }

    if (reg.struck_at[rank] == async::NEVER) {
      reg.struck_at[rank] = now;  // the first strike: the next poll may still deliver its frame
    } else if (now - reg.struck_at[rank] >= ceiling) {
      reg.struck_at[rank] = async::NEVER;
      give_up(rank, reg, silence);
    }
  }
}

void Engine::give_up(std::size_t rank, const RegisterInfo &reg, std::chrono::nanoseconds silence) {
  const system::RemoteSystem *remote = replica_remote(rank);
  if (remote == nullptr || !remote->reachable()) {
    return;
  }

  remote->set_reachable(false);
  m_engine_marks[rank] = true;
  ++m_give_ups;

  // The line carries the backend's counters. When the replica is silent because this node's own sends were dropped
  // or failed, the fault is this node's, and the counters show it.
  const backends::Backend::Stats stats = m_backend != nullptr ? m_backend->stats() : backends::Backend::Stats{};
  Logger::get().warning(
      "register {}: replica {} at position {} silent for {} ms (the bound: {} ms): marked unreachable (the engine's mark; its next frame takes it back); this node's backend so far: {} send(s) dropped, {} send completion(s) failed, {} receive error(s)",
      reg.name, rank, replica_position(rank).index(),
      std::chrono::duration_cast<std::chrono::milliseconds>(silence).count(),
      std::chrono::duration_cast<std::chrono::milliseconds>(reg.options.retransmit
                                                            * static_cast<long>(reg.options.give_up_after))
          .count(),
      stats.send_drops, stats.send_errors, stats.receive_errors);
  arm_probes();
}

bool Engine::note_alive(net::Position sender) {
  const std::size_t member = member_rank_of(sender);
  const std::size_t rank = member < m_member_to_replica.size() ? m_member_to_replica[member] : NO_REPLICA;
  if (rank == NO_REPLICA) {
    return false;  // a member that hosts no replica: no silence to clear
  }

  // The frame shows the replica alive, and answers every register's request older than it.
  m_last_frame[rank] = std::chrono::steady_clock::now();
  if (!m_engine_marks[rank]) {
    return false;  // reachable, or a mark that is not the engine's (never cleared here)
  }

  m_engine_marks[rank] = false;
  if (const system::RemoteSystem *remote = replica_remote(rank); remote != nullptr) {
    remote->set_reachable(true);
  }
  Logger::get().info("register engine: replica {} at position {} sent a frame: reachable again", rank, sender.index());
  return true;
}

void Engine::arm_probes() {
  if (!m_probe_timer.has_value()) {
    m_probe_timer = m_loop.cron(DEFAULT_RETRANSMIT, async::Policy::LOW_POWER, [this] { send_probes(); });
  } else {
    m_probe_timer->arm(DEFAULT_RETRANSMIT);
  }
}

void Engine::send_probes() {
  bool any = false;
  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    if (!m_engine_marks[rank] || replica_remote(rank) == nullptr) {
      continue;
    }
    any = true;
    send_to(replica_position(rank), MsgType::PROBE, 0, 0, 0, {});
    ++m_probes_sent;
  }
  if (!any && m_probe_timer.has_value()) {
    m_probe_timer->stop();  // every mark cleared: nothing to probe until the next give-up
  }
}

void Engine::note_probe_answer(net::Position sender) {
  if (note_alive(sender)) {
    ++m_probes_answered;  // the answer is what took the replica back
  } else {
    ++m_stale_replies;  // an answer to nobody's probe, a replica already back, or a mark that is not the engine's
  }
}

bool Engine::retired(std::size_t rank) const {
  check_batch_rank(rank);
  return m_retired[rank];
}

void Engine::retire(std::size_t rank) {
  if (m_retired[rank]) {
    return;
  }
  m_retired[rank] = true;
  Logger::get().warning(
      "register engine: replica {} at position {} retired on the one-sided plane after a failed completion (final within this run)",
      rank, replica_position(rank).index());
}

void Engine::batch_await_async(std::uint64_t generation, std::size_t required_successes,
                               std::function<void(bool)> on_complete,
                               std::optional<std::chrono::milliseconds> timeout) {
  BatchState &batch = open_batch(generation);
  if (batch.awaiting) {
    throw LogicError(ErrorCode::BATCH_STATE, "register batch already awaited");
  }

  // An await that asks for more successes than the batch has operations can never be satisfied. On the message plane
  // it would wait until the deadline, or forever without one. On the one-sided plane it would reap every completion
  // and then report a lost quorum. Both hide the caller's bug behind a delay, so the await is refused at once, and
  // the refusal closes the batch.
  if (required_successes > batch.queued) {
    close_batch(batch);
    throw LogicError(ErrorCode::BATCH_STATE,
                     "register batch cannot reach " + std::to_string(required_successes) + " successes: only "
                         + std::to_string(batch.queued) + " operations queued");
  }

  RegisterInfo &reg = *batch.reg;
  batch.required_successes = required_successes;
  batch.on_complete = std::move(on_complete);
  batch.awaiting = true;

  // The ranks' silence is read at every issue, so a dead replica is given up within the bound even when every batch
  // completes on the others.
  if (!reg.one_sided) {
    check_silence(reg);
  }

  // A replica the batch cannot do without is marked unreachable (the cluster's flag). The quorum can never be
  // reached, so the batch fails at once on both planes, and nothing is sent or posted. A dead replica the quorum can
  // spare is skipped by the paths below.
  if (const auto dead = needs_unreachable(batch); dead.has_value()) {
    batch.lost_quorum = true;
    batch.unreachable = dead;
    complete_batch(batch, Outcome::FAILED);
    return;
  }

  // Every queued operation is issued before anything is decided. An operation on this node's own rank executed when
  // it was queued, so a batch can arrive here with `required_successes` already met. Completing on that alone would
  // drop the remote operations the caller queued with it, and a quorum write to n replicas needs those delivered.
  try {
    if (reg.one_sided) {
      post_one_sided(batch, reg);
    } else if (m_backend != nullptr) {
      send_batch_pending(batch, reg);
    }
  } catch (...) {
    // The batch is over however this returns: a throw out of a send must not leave it awaiting for the rest of the
    // process.
    close_batch(batch);
    batch.on_complete = nullptr;
    throw;
  }

  if (m_backend != nullptr) {
    arm_batch_timers(batch, reg, timeout);
  }
  check_completion(batch);  // may complete inline (self ops, a single node): nothing after this touches it
}

bool Engine::batch_await(std::uint64_t generation, std::size_t required_successes,
                         std::optional<std::chrono::milliseconds> timeout) {
  BatchState &batch = open_batch(generation);
  bool done = false;
  bool succeeded = false;
  batch_await_async(
      generation, required_successes,
      [&done, &succeeded](bool result) {
        done = true;
        succeeded = result;
      },
      timeout);

  // The wait is the loop itself. Every frame goes through every routine of its tag, so this node keeps serving as a
  // replica, and every timer runs. The batch completes from the reply intake, the completion handler or its
  // deadline.
  try {
    while (!done) {
      (void) m_loop.step();
    }
  } catch (...) {
    // A step entered again (an await from inside a callback) or a throw out of the loop. The batch is abandoned,
    // not left waiting on a callback that will never run.
    close_batch(batch);
    batch.on_complete = nullptr;
    throw;
  }

  // A replica that refused the request, or answered with another size, holds another register under this id.
  if (batch.mismatch.has_value()) {
    const RegisterInfo &reg = *batch.reg;
    const Mismatch &mismatch = *batch.mismatch;
    throw ConfigError(
        ErrorCode::REGISTER_MISMATCH,
        fmt::format(
            "register {}: the replica at position {} holds {} bytes on the {} plane, this node asked for {} bytes on the {} plane",
            reg.name, mismatch.replica, mismatch.their_size,
            mismatch.their_plane == ONE_SIDED_PLANE_BYTE ? "one-sided" : "message", reg.value_size,
            reg.one_sided ? "one-sided" : "message"));
  }

  if (batch.lost_quorum && batch.unreachable.has_value()) {
    throw EnvironmentError(ErrorCode::PEER_UNREACHABLE,
                           fmt::format("register batch needs replica {} at position {}, which is unreachable",
                                       *batch.unreachable, replica_position(*batch.unreachable).index()));
  }
  if (batch.lost_quorum) {
    throw EnvironmentError(ErrorCode::PEER_UNREACHABLE,
                           "register batch lost its quorum: only " + std::to_string(batch.ok_count) + " of "
                               + std::to_string(replicas()) + " replicas completed");
  }
  return succeeded;
}

// --- one-sided plane -----------------------------------------------------

std::optional<std::size_t> Engine::rank_of_landing_slot(const BatchState &batch, std::uint16_t landing_slot) {
  // The batch's own record says which rank a landing slot answers for. A landing slot cannot be derived from the
  // peer, since the ring hands out one of several per target, and it must not be. A completion attributed by position
  // would make a straggler of the previous batch look like this batch's answer. The scan is linear over at most
  // MAX_REPLICAS ranks.
  for (std::size_t rank = 0; rank < batch.landing_slots.size(); ++rank) {
    if (batch.landing_slots[rank] == landing_slot) {
      return rank;
    }
  }
  return std::nullopt;
}

std::uint16_t Engine::post_query(const RegisterInfo &reg, std::size_t rank) {
  const net::Position target = replica_position(rank);
  return m_one_sided->post_read(target, reg.word_index);
}

std::uint16_t Engine::post_cas(const RegisterInfo &reg, std::size_t rank, std::uint64_t compare, std::uint64_t swap) {
  const net::Position target = replica_position(rank);
  return m_one_sided->post_cas(target, reg.word_index, compare, swap);
}

std::uint16_t Engine::post_write(const RegisterInfo &reg, std::size_t rank, std::uint64_t value) {
  const net::Position target = replica_position(rank);
  return m_one_sided->post_write(target, reg.word_index, value);
}

void Engine::post_one_sided(BatchState &batch, const RegisterInfo &reg) {
  for (std::size_t rank = 0; rank < replicas(); ++rank) {
    if (batch.ops[rank] == BatchState::Op::NONE || is_dead(rank, Plane::ONE_SIDED)) {
      continue;
    }

    const auto *base = batch.operands.data() + operands_offset(rank, reg.value_size);
    std::uint64_t operand = 0;
    std::uint64_t compare = 0;
    try {
      std::uint16_t landing_slot = NO_LANDING_SLOT;
      switch (batch.ops[rank]) {
        case BatchState::Op::READ: landing_slot = post_query(reg, rank); break;
        case BatchState::Op::WRITE:
          std::memcpy(&operand, base, sizeof(operand));
          landing_slot = post_write(reg, rank, operand);
          break;
        case BatchState::Op::CAS:
          std::memcpy(&compare, base, sizeof(compare));
          std::memcpy(&operand, base + sizeof(compare), sizeof(operand));
          landing_slot = post_cas(reg, rank, compare, operand);
          break;
        case BatchState::Op::NONE: continue;
      }

      batch.landing_slots[rank] = landing_slot;  // the completion finds the batch by this landing slot
      ++batch.posted;
    } catch (const LogicError &e) {
      // Every landing slot of this one target is held by operations that earlier batches walked away from. The rank
      // is not dead and the register is fine: the rank gets no post this round, and its ring frees itself as those
      // completions are dequeued. The catch is per rank, so the rest of the fan-out still goes out. It takes this
      // one error code only. Any other throw out of a post means the operation was never viable: no atomics, a word
      // outside the peer's plane, a failed `ibv_post_send`.
      if (e.code() != ErrorCode::LANDING_RING_EXHAUSTED) {
        throw;
      }
      Logger::get().warning("the register engine skipped rank {} this batch: {}", rank, e.what());
    }
  }
}

void Engine::on_one_sided_completion(const backends::OneSided::Completion &completion) {
  // Find the batch in use that posted this landing slot, and the rank it posted for: a scan of the batch states that
  // skips the free ones. No owner means a straggler of a batch that ended, which the backend frees.
  BatchState *owner_batch = nullptr;
  std::size_t rank = 0;
  for (BatchState &candidate : m_batch_states) {
    if (candidate.generation == 0) {
      continue;
    }
    if (const auto owner = rank_of_landing_slot(candidate, completion.slot); owner.has_value()) {
      owner_batch = &candidate;
      rank = *owner;
      break;
    }
  }
  if (owner_batch == nullptr) {
    return;
  }

  BatchState &batch = *owner_batch;
  batch.landing_slots[rank] = NO_LANDING_SLOT;  // resolved: it can answer only once
  ++batch.resolved;
  if (!completion.ok) {
    // The backend marked the peer unreachable (the cluster's flag) before this handler ran. The rank is retired on
    // this plane for the run: a probe over the message plane may take the flag back, but not the retirement. The
    // rank is resolved without a success, and `check_completion` decides whether the quorum is lost.
    retire(rank);
    check_completion(batch);
    return;
  }

  // A WRITE's landing word holds the value this node staged, not anything the target returned. Harvesting it would
  // report this node's own operand as the replica's state. The kind is read from the completion, which a stale view
  // of what the rank was asked cannot get wrong.
  if (completion.op != backends::OneSided::Op::WRITE) {
    const RegisterInfo *const reg = batch.reg;
    if (reg != nullptr) {
      const std::uint64_t word = m_one_sided->landing_word(completion.slot);
      std::memcpy(batch.results.data() + (rank * reg->value_size), &word, reg->value_size);
    }
  }
  mark_succeeded(batch, rank);
  check_completion(batch);  // may end the batch: nothing after this touches it
}

}  // namespace commpass::registers
