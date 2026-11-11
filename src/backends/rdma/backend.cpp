#include "backends/rdma/backend.h"

#include "backends/payload_limit.h"
#include "backends/rdma/multicast_decision.h"
#include "mem/arena_geometry.h"
#include "net/frame_filter.h"
#include "net/header/frame_header.h"
#include "net/wire.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <poll.h>
#include <stdexcept>

/*
 * The paths of the RDMA backend (layer 7, backends/rdma): the construction with the multicast decision and the
 * byte-order probe, and a packet built in a send slot. Then the three transmits with the drain at a post's head and
 * the completions of the receive queue dispatched. Then the readiness contract over the completion channel, the
 * passive writes and reads, the one-sided posts and the blocking verbs over the landing ring. Last, the one drain of
 * the send queue that routes every completion to its owner, and the registry entry with the capability blob. The
 * header carries the contract.
 */

namespace commpass::backends::rdma {

namespace {
/** A node's name for a log line: the peer's name, or the name of this node when it has one, else "self". */
std::string peer_name_of(const system::Cluster &cluster, net::Position position) {
  if (const system::RemoteSystem *peer = cluster.find_remote(position); peer != nullptr) {
    return peer->name();
  }
  return cluster.local().has_name() ? cluster.local().name() : std::string("self");
}
}  // namespace

/** A temporary geometry would not outlive the reference the helper returns. */
const mem::ArenaGeometry &agreed_geometry(mem::ArenaGeometry &&arena, const system::Cluster &cluster) = delete;

/**
 * The geometry this node's arena is built from, after every peer's record agreed with it. A peer's landing address is
 * `base + slot * stride` on the layout of this node. So a peer whose RDMA blob advertised another geometry is refused
 * before a queue pair is built.
 * \throws `ConfigError` (`peer-record`) when a peer's geometry differs, naming the peer and the fields.
 */
const mem::ArenaGeometry &agreed_geometry(const mem::ArenaGeometry &arena, const system::Cluster &cluster) {
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    if (remote.arena_geometry().has_value() && *remote.arena_geometry() != arena) {
      throw ConfigError(
          ErrorCode::PEER_RECORD,
          fmt::format(
              "RDMA: {}'s arena geometry differs from this node's ({}): every node's arena has the layout a one-sided write lands on (Options::arena, the same on every node)",
              remote.name(), mem::mismatch(arena, *remote.arena_geometry())));
    }
  }
  return arena;
}

Backend::Backend(const system::Cluster &cluster, system::NetworkInterface &interface, RdmaMulticast multicast,
                 async::Policy wait, std::optional<unsigned> queue, const mem::ArenaGeometry &arena)
    : backends::Backend(cluster.self(), cluster.size()), m_cluster(cluster), m_arena(agreed_geometry(arena, cluster)),
      m_context(cluster, interface, m_arena, queue), m_send_fanout(m_arena.send_slots()),
      m_retx_fanout(m_arena.receive_slots()),
      m_first_group_slot(MulticastChannel::first_receive_slot_of(m_arena.geometry())), m_wait(wait) {
  size_held_slots(m_arena.receive_slots());

  // Hardware multicast is best-effort. It needs the cluster interface's port to be an active Ethernet (RoCE) port: a
  // native InfiniBand group would need a subnet-manager join. Without it, multicast() takes the unicast loop; the
  // channel never picks another port of the device.
  const auto port = static_cast<std::uint8_t>(interface.default_rdma_port().port_index());

  // The group is a cluster-wide decision: every node reads every node's flag from the records, so every node builds
  // the channel or none does. The nodes that lack an active Ethernet port are named. A per-node decision would give
  // some nodes a group and others the loop.
  std::vector<PortReport> remote_ports;
  for (const system::RemoteSystem &remote : cluster.remotes()) {
    remote_ports.push_back(
        PortReport{.position = remote.position(), .ethernet_active = remote.interface().is_ethernet_active()});
  }
  const MulticastDecision decision = decide_multicast(
      PortReport{.position = cluster.self(), .ethernet_active = interface.is_ethernet_active()}, remote_ports);

  // The channel is built only when the option allows it, the cluster has peers and every node's port takes a group.
  if (multicast == RdmaMulticast::OFF) {
    m_multicast_status = "disabled by Options::rdma_multicast; multicast() uses the unicast loop";
  } else if (cluster.remotes().empty()) {
    // A cluster of one: a group would have nobody in it.
    m_multicast_status = "no peers: multicast() has nobody to reach";
  } else if (!decision.group) {
    std::string lacking;
    for (const net::Position position : decision.lacking) {
      lacking += (lacking.empty() ? "" : ", ") + peer_name_of(cluster, position);
    }
    m_multicast_status =
        fmt::format("unicast fan-out, decided cluster-wide: no active Ethernet (RoCE) port on {}", lacking);
  } else {
    try {
      m_multicast =
          std::make_unique<MulticastChannel>(m_context.device_context(), m_context.pd(), m_context.lkey(),
                                             m_context.send_cq(), m_context.receive_cq(), cluster, m_arena, port);

      // The group's queue pair owns the top slots of the RECEIVE area; the UC context left them off its shared queue.
      for (std::size_t i = m_multicast->first_receive_slot(); i < m_arena.receive_slots(); ++i) {
        m_context.pending_receive_request().set(i);
        m_multicast->post_receive_slot(i);
      }

      m_multicast_status = fmt::format("hardware group on port {}", port);
    } catch (const std::exception &e) {
      m_multicast = nullptr;
      m_multicast_status = fmt::format("unavailable ({}); multicast() uses the unicast loop", e.what());
    }
  }

  if (m_multicast == nullptr && decision.group && multicast != RdmaMulticast::OFF && !cluster.remotes().empty()) {
    Logger::get().warning("RDMA multicast {}", m_multicast_status);  // the device refused a group every node agreed on
  } else {
    Logger::get().info("RDMA multicast: {}", m_multicast_status);
  }

  // The read channel's handshake round runs on every node at construction, after the UC one inside the context's
  // constructor. It takes the context itself: the round also advertises the context's atomic word plane (key, base,
  // word count) beside the RC pair numbers.
  m_read = std::make_unique<ReadChannel>(m_context, cluster, interface, m_arena);

  if (atomic_supported()) {
    probe_atomic_byte_order();
  }
}

// The order is probed, not assumed: the identity holds on mlx4, mlx5 and rxe, and another device may answer otherwise.
// The probe has a word of its own, the plane's last (PROBE_WORD). No register gets it, so the probe never writes a
// word a register lives in. The probe leaves it zero.
void Backend::probe_atomic_byte_order() {
  // The eight bytes of each value all differ, so a byte-swapped operand can never be read as the value itself.
  constexpr std::uint64_t known = 0x0102030405060708ULL;
  constexpr std::uint64_t replacement = 0x1112131415161718ULL;
  constexpr std::size_t probe = BaseContext::PROBE_WORD;

  // One CAS against the known value: what the responder returns says the order.
  std::uint64_t *word = m_context.atomic_word(probe);
  *word = known;
  const std::uint16_t first = post_cas_atomic_self(probe, known, replacement);  // under the identity shims
  await_slot(first);
  const std::uint64_t found = *m_context.scratch_word(first);
  const std::optional<AtomicByteOrder> order = atomic_byte_order(known, found);
  if (!order.has_value()) {
    *word = 0;
    throw EnvironmentError(
        ErrorCode::ATOMIC_BYTE_ORDER,
        fmt::format(
            "one-sided atomics: a CAS of {:#018x} returned {:#018x}, neither host nor swapped byte order; refusing to run registers on this device",
            known, found));
  }
  m_atomic_order = *order;

  if (*order == AtomicByteOrder::SWAPPED) {
    // Confirm with the shim in force: this CAS must see the value, and a byte-transparent READ must see what it
    // swapped in.
    *word = known;
    const std::uint16_t second = post_cas_atomic_self(probe, known, replacement);
    await_slot(second);
    const std::uint16_t read = post_read_atomic_self(probe);
    await_slot(read);
    if (*m_context.scratch_word(second) != known || *m_context.scratch_word(read) != replacement) {
      *word = 0;
      throw EnvironmentError(ErrorCode::ATOMIC_BYTE_ORDER,
                             "one-sided atomics: the byte-order shim does not make CAS and READ agree on this device");
    }
  }

  *word = 0;
  Logger::get().debug("RDMA one-sided atomics: operand byte order {}",
                      *order == AtomicByteOrder::IDENTITY ? "host (identity)" : "wire (swapped)");
}

net::Packet<mem::ViewBuffer> Backend::create_packet(net::Position /*peer*/, std::size_t payload_bytes) {
  return create_packet(payload_bytes);  // RDMA does not fill any header with remote information.
}

/** A packet of `payload_bytes` in a free send slot, its frame header reset to the default: the one every send and
 * multicast builds. */
net::Packet<mem::ViewBuffer> Backend::create_packet(std::size_t payload_bytes) {
  check_payload(payload_bytes, m_arena.slot_bytes() - decltype(m_context)::Headers::size,
                "the RDMA backend's send slot");
  const std::size_t slot = m_arena.first_available<mem::BufferedArena::BufferType::SEND>();
  auto bytes = m_arena.buffer<mem::BufferedArena::BufferType::SEND>(slot).slice(
      0, payload_bytes + decltype(m_context)::Headers::size);
  m_arena.acquire<mem::BufferedArena::BufferType::SEND>(slot);
  auto packet = net::Packet<mem::ViewBuffer>::create<decltype(m_context)::Headers>(std::move(bytes));
  net::frame_header(packet) = net::FrameHeader{};
  return packet;
}

namespace {
/**
 * What goes on the wire for a packet: from its frame header to its end. A packet received through the multicast group
 * starts with the GRH the fabric prepended. Re-sending it (an ack, an echo) posts from the frame header on, which for
 * every other packet is the whole buffer.
 */
mem::ViewBuffer wire_of(net::Packet<mem::ViewBuffer> &packet) {
  const std::size_t from = packet.header_bytes() - net::FrameHeader::size;
  return packet.buffer().slice(from, packet.size() - from);
}
}  // namespace

void Backend::drain_before_post() {
  // One drain per batch of posts: a drain per post would pay an ibv_poll_cq per packet to reap the previous send's
  // completion. Every drain, whoever ran it, resets the count (drain_send_cq). A pool running low drains whatever the
  // count: the send pool (slots held by a caller, completions late) and the receive pool too. The receive pool is
  // held by the received frames a caller retains or re-sends, until this drain reaps their RETX completion.
  if (m_posts_since_drain >= DRAIN_EVERY_POSTS
      || m_arena.free_count<mem::BufferedArena::BufferType::SEND>() < DRAIN_EVERY_POSTS
      || m_arena.free_count<mem::BufferedArena::BufferType::RECEIVE>() < DRAIN_EVERY_POSTS) {
    drain_send_cq();  // DRAIN_EVERY_POSTS posts have gone by without one, or a pool is low
  }

  // This post is counted after the drain. So the first idle poll after it drains too, even when this post ran the head
  // drain.
  ++m_posts_since_drain;
}

/**
 * Drains at the head of the post, then posts once to the peer's pair under the packet's slot. A received frame re-sent
 * is acquired for the duration of its post, and a refused post drops the frame. The post starts at the frame header: a
 * group frame's GRH stays behind, so the id names the packet's slot, not where the wire starts.
 */
bool Backend::transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) {
  drain_before_post();
  const auto &[area, slot] = m_arena.find_buffer(packet);
  const bool retx = area == mem::BufferedArena::BufferType::RECEIVE;
  if (retx && is_held(slot)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "RDMA: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            slot));
  }
  if (retx) {
    // A SEND slot was acquired by create_packet; a received frame re-sent is acquired here.
    m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(slot);
  }

  const WorkRequestID id(retx ? WorkRequestID::RETX : WorkRequestID::SEND, static_cast<std::uint16_t>(slot));
  if (!m_context.create_send_request(peer, wire_of(packet), id)) {
    // The device refused the post (the queue full, the pair gone): the frame is dropped and counted. A SEND slot goes
    // back to the arena, a re-sent RECEIVE slot back to its receive path.
    drop_unposted(area, slot);
    return false;
  }
  return true;
}

void Backend::drop_unposted(mem::BufferedArena::BufferType area, std::size_t slot) {
  ++m_stats.send_drops;
  if (area == mem::BufferedArena::BufferType::RECEIVE) {
    m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(slot);
    repost_receive(slot);
  } else {
    m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
  }
}

void Backend::complete_send_wc(const ibv_wc &completion) {
  if (completion.status != IBV_WC_SUCCESS) {
    // A send or re-send that did not reach its peer (a flushed or retried-out work request). The slot is freed as for
    // a success, the failure counted, the peer the pair names marked unreachable. Never a throw: the model is
    // best-effort and the loop goes on.
    ++m_stats.send_errors;
    if (const auto peer = m_context.position_of_qpn(completion.qp_num); peer.has_value()) {
      mark_unreachable(*peer);
    }
  }
  complete_send(WorkRequestID(completion.wr_id));
}

void Backend::mark_unreachable(net::Position peer) {
  // Peer failure is a state: the first completion that names a peer dead flips the cluster's flag, once. The register
  // engine reads the flag and takes back only the peers its own give-up marked. A mark made here is never cleared by
  // the library, though the application may clear it.
  const system::RemoteSystem *remote = m_cluster.find_remote(peer);
  if (remote == nullptr || !remote->reachable()) {
    return;
  }

  remote->set_reachable(false);
  ++m_stats.unreachable_marks;
  Logger::get().warning("RDMA: a completion to position {} failed: the peer is marked unreachable (crash-stop)",
                        peer.index());
}

/** A SEND slot is released on its last completion (a broadcast owes one per peer); a re-sent RECEIVE slot goes back to
 * its queue pair on its last. */
void Backend::complete_send(const WorkRequestID &id) {
  switch (id.type()) {
    case WorkRequestID::SEND:
      if (m_send_fanout.completed(id.queue_index())) {
        m_arena.release<mem::BufferedArena::BufferType::SEND>(id.queue_index());
      }
      break;
    case WorkRequestID::RETX:
      // A received buffer re-sent: on its last completion it goes back to the queue pair it came from.
      if (m_retx_fanout.completed(id.queue_index())) {
        m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(id.queue_index());
        repost_receive(id.queue_index());
      }
      break;
    default: break;
  }
}

void Backend::repost_receive(std::size_t slot) {
  if (receive_queue_of(slot, m_multicast != nullptr, m_first_group_slot) == ReceiveQueue::GROUP) {
    if (m_context.pending_receive_request().test(slot)) {
      return;  // already posted to the group (the pending bit is honoured as the UC repost honours it)
    }
    m_context.pending_receive_request().set(slot);
    m_multicast->post_receive_slot(slot);
  } else {
    m_context.create_receive_request(slot);
  }
}

/**
 * Sends the packet to every peer by one post each: the unicast fan-out. Every post carries the slot, which the
 * fan-out count releases on the last completion. The count is armed before the first post and lowered by the posts the
 * device refused. A slot no post took, or that has no peer to go to, goes back at once.
 */
bool Backend::transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) {
  drain_before_post();
  const auto &[area, slot] = m_arena.find_buffer(packet);
  const bool retx = area == mem::BufferedArena::BufferType::RECEIVE;
  if (retx && is_held(slot)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "RDMA: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            slot));
  }
  if (retx) {
    // A re-transmitted receive buffer; a SEND buffer is acquired already.
    m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(slot);
  }

  const auto &remotes = m_cluster.remotes();
  if (remotes.empty()) {
    // Nothing to post, so no completion will ever release the slot: it goes back at once.
    if (retx) {
      m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(slot);
      repost_receive(slot);
    } else {
      m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
    }
    return true;
  }

  // One work request per remote, all carrying this slot. The count must end at the posts the device accepted: a
  // refused post never completes, so counting it would hold the slot for ever.
  const mem::ViewBuffer wire = wire_of(packet);
  // The id names the packet's slot, not the wire's start: the wire of a group frame starts after its GRH.
  const WorkRequestID id(retx ? WorkRequestID::RETX : WorkRequestID::SEND, static_cast<std::uint16_t>(slot));
  std::uint16_t posted = 0;
  SendFanout &fanout = retx ? m_retx_fanout : m_send_fanout;
  fanout.arm(slot, static_cast<std::uint16_t>(remotes.size()));  // before the first completion can arrive
  for (const auto &remote : remotes) {
    if (m_context.create_send_request(remote.position(), wire, id)) {
      ++posted;
    } else {
      ++m_stats.send_drops;
    }
  }
  m_posts_since_drain += remotes.size() - 1;  // the fan-out is that many posts (the first was counted at the head)

  if (posted == remotes.size()) {
    return true;
  }

  if (posted == 0) {
    // Nothing was accepted: no completion will free the slot (the first complete_send would, on a count of one).
    fanout.arm(slot, 0);
    if (retx) {
      m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(slot);
      repost_receive(slot);
    } else {
      m_arena.release<mem::BufferedArena::BufferType::SEND>(slot);
    }
    return false;
  }

  // Some were refused: the accepted posts' completions free the slot, so the count is lowered by the refusals.
  // The completions already dequeued, if any, decremented it: the arm above happened before the first post.
  fanout.arm(slot, static_cast<std::uint16_t>(fanout.pending(slot) - (remotes.size() - posted)));
  return false;
}

/** One post to the group's address handle when the cluster has a group, else the unicast fan-out. */
bool Backend::transmit(net::Packet<mem::ViewBuffer> &packet) {
  if (m_multicast == nullptr) {
    return transmit_broadcast(packet);
  }

  drain_before_post();
  const auto &[area, slot] = m_arena.find_buffer(packet);
  if (area == mem::BufferedArena::BufferType::RECEIVE && is_held(slot)) {
    throw LogicError(
        ErrorCode::HELD_FRAME_SENT,
        fmt::format(
            "RDMA: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)",
            slot));
  }
  if (area == mem::BufferedArena::BufferType::RECEIVE) {
    m_arena.acquire<mem::BufferedArena::BufferType::RECEIVE>(slot);  // re-transmission of a received buffer
  }

  const WorkRequestID::Type type =
      area == mem::BufferedArena::BufferType::RECEIVE ? WorkRequestID::RETX : WorkRequestID::SEND;
  if (!m_multicast->post_send(wire_of(packet), WorkRequestID(type, static_cast<std::uint16_t>(slot)))) {
    drop_unposted(area, slot);
    return false;
  }
  return true;
}

void Backend::dispatch_receive_completion(const struct ibv_wc &completion, FrameSink &sink, std::size_t &delivered) {
  const WorkRequestID id(completion.wr_id);
  m_context.pending_receive_request().reset(id.queue_index());
  if (id.type() != WorkRequestID::RECEIVE) {
    throw LogicError(ErrorCode::INTERNAL, "Received work request is not a receive");
  }

  if (completion.status != IBV_WC_SUCCESS) {
    // A receive completion with an error status (a flushed receive, a local protection error): nothing is delivered,
    // the slot goes back to its queue pair, the error is counted. A framework whose protocols tolerate crashed peers
    // does not die of the first sign of one.
    ++m_stats.receive_errors;
    repost_receive(id.queue_index());
    return;
  }

  // The frame header says what arrived. It sits after the GRH the fabric prepends on the group's queue pair, and at
  // the start on a UC one.
  mem::ViewBuffer buffer =
      m_arena.buffer<mem::BufferedArena::BufferType::RECEIVE>(id.queue_index()).slice(0, completion.byte_len);
  const bool from_group = m_multicast != nullptr && completion.qp_num == m_multicast->qpn();
  const std::size_t grh_bytes = from_group ? net::GRHeader::size : 0;
  const std::size_t payload_bytes = completion.byte_len > grh_bytes ? completion.byte_len - grh_bytes : 0;
  const net::FrameKind kind = net::classify(buffer.data() + grh_bytes, payload_bytes, m_cluster.size());
  net::FrameHeader header;
  if (kind == net::FrameKind::FRAME) {
    std::memcpy(&header, buffer.data() + grh_bytes, net::FrameHeader::size);
  }

  // The slot goes back to its queue pair unless a transmission inside the callback took it: its completion re-posts
  // it then.
  const auto repost = [&] {
    if (!m_arena.available<mem::BufferedArena::BufferType::RECEIVE>(id.queue_index())) {
      return;
    }
    repost_receive(id.queue_index());
  };

  // A bootstrap straggler and a foreign frame are counted and dropped.
  switch (kind) {
    case net::FrameKind::STRAGGLER:
      ++m_stats.stragglers;
      repost();
      return;
    case net::FrameKind::FOREIGN:
      ++m_stats.foreign;
      repost();
      return;
    case net::FrameKind::FRAME: break;
  }

  if (from_group) {
    // The sender is the header's position, not the GRH's source GID. This node's own frame, which the group loops
    // back, is dropped.
    if (header.sender() != m_self) {
      auto packet = net::Packet<mem::ViewBuffer>::create<MulticastHeaders>(
          buffer.slice(0, MulticastHeaders::size + header.length()));
      net::Frame<> frame = frame_for(header.sender(), packet, id.queue_index());
      sink(frame);
      ++delivered;
      if (consumed(frame)) {
        return;  // the slot is the holder's: re-posted when its Held dies (release_slot)
      }
    }
    repost();
    return;
  }

  // A UC completion names the queue pair it arrived on; the header must agree.
  std::optional<BaseContext::Received> received =
      m_context.received(completion, buffer.slice(0, net::FrameHeader::size + header.length()));
  if (!received.has_value() || received->sender != header.sender()) {
    ++m_stats.foreign;
    repost();
    return;
  }

  net::Frame<> frame = frame_for(received->sender, received->packet, id.queue_index());
  sink(frame);
  ++delivered;
  if (consumed(frame)) {
    return;  // the slot is the holder's: re-posted when its Held dies (release_slot)
  }
  repost();
}

std::size_t Backend::poll(std::size_t max, FrameSink &sink) {
  std::size_t delivered = 0;
  if (m_stashed.has_value() && max > 0) {
    const ibv_wc stashed = *m_stashed;
    m_stashed.reset();
    dispatch_receive_completion(stashed, sink, delivered);
    --max;
  }

  const int dequeued =
      ibv_poll_cq(m_context.receive_cq().get(), static_cast<int>(std::min<std::size_t>(max, m_receive_wc.size())),
                  m_receive_wc.data());
  if (dequeued < 0) {
    throw EnvironmentError(ErrorCode::VERBS_POLL, "Failed to poll completion queue");
  }
  for (int i = 0; i < dequeued; ++i) {
    dispatch_receive_completion(m_receive_wc[static_cast<std::size_t>(i)], sink, delivered);
  }

  // The send side's one drain. Its one-sided completions count as events of this poll: a one-sided batch has no frame
  // to wait for, and the loop ends an iteration on what poll reports. The drain runs on every poll while a one-sided
  // operation is outstanding. Otherwise it runs once, in the first poll after a post that delivers no frame. That
  // idle poll reaps the post's completion off the critical path, so the head drain's batch does not build up there.
  // A poll that delivers frames skips the drain, and a spin with nothing posted polls the receive queue alone.
  // \see DRAIN_EVERY_POSTS
  if (m_one_sided_outstanding > 0 || (delivered == 0 && m_posts_since_drain > 0)) {
    return delivered + drain_send_cq();
  }
  return delivered;
}

int Backend::readiness_fd() const noexcept {
  return m_context.receive_cq().channel_fd();
}

void Backend::release_slot(std::size_t slot) noexcept {
  try {
    repost_receive(slot);
  } catch (const std::exception &e) {
    // A post the device refused: the slot is lost to the queue, counted as a receive error.
    ++m_stats.receive_errors;
    Logger::get().warning("RDMA: the released slot {} could not be re-posted: {}", slot, e.what());
  }
}

bool Backend::arm_readiness() {
  if (ibv_req_notify_cq(m_context.receive_cq().get(), 0) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POLL, "ibv_req_notify_cq failed");
  }

  // A completion that landed before the arming raises no event: take it off the queue, hand it to the next poll, and
  // tell the caller not to block.
  ibv_wc completion{};
  const int dequeued = ibv_poll_cq(m_context.receive_cq().get(), 1, &completion);
  if (dequeued < 0) {
    throw EnvironmentError(ErrorCode::VERBS_POLL, "Failed to poll completion queue");
  }
  if (dequeued == 1) {
    m_stashed = completion;
  }
  return dequeued == 1;
}

void Backend::acknowledge_readiness() {
  ibv_cq *event_queue = nullptr;
  void *event_context = nullptr;
  if (ibv_get_cq_event(m_context.receive_cq().channel(), &event_queue, &event_context) != 0) {
    throw EnvironmentError(ErrorCode::VERBS_POLL, "ibv_get_cq_event failed");
  }
  ibv_ack_cq_events(event_queue, 1);
}

async::Policy Backend::idle_policy() const noexcept {
  return m_wait;
}

mem::ViewBuffer Backend::buffer(std::size_t slot) const {
  return m_arena.buffer<mem::BufferedArena::BufferType::LANDING>(slot);
}

net::Packet<mem::ViewBuffer> Backend::packet_for(net::Position peer, std::size_t payload_bytes) {
  require_peer(peer);  // before the slot is taken (the convenience's contract)
  return create_packet(payload_bytes);
}

/**
 * Posts a one-sided WRITE of the packet's body into the peer's landing slot, over the UC pair to the peer. The body
 * alone goes: nothing dispatches a landing slot, and the peer reads it from its first byte. The SEND slot is released
 * by the write's completion as a send's, through the same drains. Those are the head drain once per batch or on a low
 * pool, and the first idle poll after the post. A drain at every write's head would add an `ibv_poll_cq` to every
 * write.
 */
void Backend::write(net::Position peer, std::size_t slot, net::Packet<mem::ViewBuffer> &packet) {
  require_peer(peer);  // the queue-pair table has no pair at self and ends at the cluster's size
  if (!m_arena.is_type<mem::BufferedArena::BufferType::SEND>(packet)) {
    throw LogicError(ErrorCode::FOREIGN_BUFFER, "Buffer is not a send buffer");
  }

  drain_before_post();
  const auto &[area, send_slot] = m_arena.find_buffer(packet);
  const auto &[rkey, remote_address] = m_context.remote_passive_info(peer, slot);
  const mem::ViewBuffer body = packet.buffer().slice(packet.header_bytes(), packet.size() - packet.header_bytes());
  m_context.post_write(peer, remote_address, rkey, body, send_slot);
}

/**
 * Posts a one-sided READ of the peer's landing slot into a local one, over the RC pair of the read channel, and waits
 * for it. The drain runs until this read's completion turns up, routing every other completion it meets to its owner;
 * a failed read is the peer unreachable.
 */
void Backend::read(net::Position peer, std::size_t remote_slot, std::size_t local_slot, std::size_t length) {
  refuse_nested_wait();  // before the post: nothing is left in flight by the refusal
  const WaitGuard waiting(m_awaiting);
  drain_send_cq();
  const auto &[rkey, remote_address] = m_context.remote_passive_info(peer, remote_slot);
  m_read->post_read(peer, remote_address, rkey, local_slot, length);

  // The wait is safe because one thread posts all the send-side work: nobody else can consume this completion.
  m_awaited_read = local_slot;
  m_awaited_read_done = false;
  m_awaited_read_ok = false;
  while (!m_awaited_read_done) {
    drain_send_cq();
  }
  m_awaited_read.reset();

  if (!m_awaited_read_ok) {
    throw EnvironmentError(ErrorCode::PEER_UNREACHABLE, "Passive read failed (remote unreachable or dead)");
  }
}

std::size_t Backend::target_index(net::Position peer) const {
  // The peer's position is also the index of its slot in every per-peer table the read channel owns.
  const std::size_t position = m_read->peer_position(peer);

  // One landing ring per peer, and the last one belongs to the loopback pair. A wider cluster would share landing
  // rings between peers or step on SELF_TARGET, so it is refused here. A throw and not an assert: the corruption would
  // be silent in a release build.
  if (position >= BaseContext::SELF_TARGET) {
    throw LogicError(ErrorCode::OUT_OF_RANGE, "Remote index outside the one-sided atomic scratch plane");
  }
  return position;
}

void Backend::check_atomic(net::Position target, std::size_t word) const {
  if (!atomic_supported()) {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED, "One-sided atomics not supported");
  }

  // Against a peer the bound is what that peer advertised, not this node's constant. A peer that cannot serve atomics
  // advertises zero words, so one comparison rejects both the word outside the plane and the incapable peer. Against
  // this node the bound is the whole plane, the probe's word included. `words()` reports REGISTER_WORDS, so a
  // register never names that word; a caller of the raw verbs may.
  const std::size_t plane =
      target == m_cluster.self() ? BaseContext::ATOMIC_DATA_WORDS : m_read->remote_atomic_words(target);
  if (word >= plane) {
    throw LogicError(ErrorCode::OUT_OF_RANGE, "Atomic word outside the target's advertised plane");
  }
}

Backend::OneSidedCompletion Backend::reap_one_sided_wc(const ibv_wc &completion) {
  const WorkRequestID id(completion.wr_id);
  OneSidedCompletion out{};
  out.slot = id.queue_index();
  out.ok = completion.status == IBV_WC_SUCCESS;

  // The ring says whether this completion is still anybody's. The wr_id names a slot and the generation that slot had
  // when the operation was posted. So a completion whose slot was released already is recognised here, not read as the
  // current owner's result.
  out.reaped = m_landing.inspect(out.slot, id.generation());
  out.live = out.reaped.live;
  if (!out.live) {
    return out;
  }

  out.kind = out.reaped.kind;
  out.target = out.reaped.target;
  if (out.kind == WorkRequestID::ATOMIC_CAS && out.ok) {
    // The responder's answer is normalised where it lands, so every reader of a landing word sees host byte order.
    std::uint64_t *landing = m_context.scratch_word(out.slot);
    *landing = from_device(*landing, m_atomic_order);
  }
  return out;
}

void Backend::finish_one_sided(const OneSidedCompletion &completion) {
  m_landing.release(completion.reaped);
}

void Backend::await_slot(std::uint16_t slot) {
  // The wait is safe because one thread posts all the send-side work. It is refused from inside the handler the drain
  // runs, since the backend has one await state. The operation the refused verb posted completes later and reaches the
  // handler.
  refuse_nested_wait();
  const WaitGuard waiting(m_awaiting);
  m_awaited_slot = slot;
  m_awaited_done = false;
  m_awaited_ok = false;
  while (!m_awaited_done) {
    drain_send_cq();
  }
  m_awaited_slot.reset();

  if (!m_awaited_ok) {
    throw EnvironmentError(ErrorCode::PEER_UNREACHABLE, "One-sided atomic failed (remote unreachable or dead)");
  }
}

void Backend::refuse_nested_wait() const {
  if (m_awaiting) {
    throw LogicError(
        ErrorCode::NESTED_WAIT,
        "RDMA: a blocking one-sided verb or passive read from inside a completion handler, which runs inside another verb's wait (the backend has one await state: post from a handler, do not block)");
  }
}

bool Backend::atomic_supported() const {
  return m_context.atomic_capable();
}

std::size_t Backend::atomic_words() const {
  // Zero says this device cannot serve one-sided atomics. The count is the local region's capacity, not what the read
  // handshake advertises: a member advertises this count and a client advertises zero. A client's region stays
  // allocated, since it still initiates and its landing rings live there. \see ReadChannel::advertised_words
  return m_context.atomic_capable() ? BaseContext::REGISTER_WORDS : 0;  // the plane minus the probe's word
}

std::uint32_t Backend::remote_atomic_words(net::Position peer) const {
  return m_read->remote_atomic_words(peer);
}

/** A blocking verb is the posting path plus a wait for its own slot (\see await_slot). */
std::uint64_t Backend::read_word(net::Position peer, std::size_t word) {
  const std::uint16_t slot = post_read_atomic(peer, word);
  await_slot(slot);
  // A plain RDMA READ is byte-transparent: the word arrives as it sits in the peer's memory, which is host order on a
  // homogeneous cluster. It is read after the await freed the slot: nothing posts in between, so the word still holds
  // this operation's result.
  return *m_context.scratch_word(slot);
}

void Backend::write_word(net::Position peer, std::size_t word, std::uint64_t value) {
  await_slot(post_write_atomic(peer, word, value));
}

std::uint64_t Backend::cas_word(net::Position peer, std::size_t word, std::uint64_t compare, std::uint64_t swap) {
  const std::uint16_t slot = post_cas_atomic(peer, word, compare, swap);
  await_slot(slot);
  return *m_context.scratch_word(slot);  // normalised when the completion was reaped
}

std::uint16_t Backend::post_read_atomic(net::Position peer, std::size_t word) {
  const std::size_t target = target_index(peer);
  check_atomic(peer, word);
  return post_one_sided(target, WorkRequestID::ATOMIC_READ, [&](std::uint64_t *landing, WorkRequestID id) {
    m_read->post_read_word(peer, word, landing, m_context.atomic_lkey(), id);
  });
}

std::uint16_t Backend::post_cas_atomic(net::Position peer, std::size_t word, std::uint64_t compare,
                                       std::uint64_t swap) {
  const std::size_t target = target_index(peer);
  check_atomic(peer, word);
  return post_one_sided(target, WorkRequestID::ATOMIC_CAS, [&](std::uint64_t *landing, WorkRequestID id) {
    m_read->post_cas_word(peer, word, to_device(compare, m_atomic_order), to_device(swap, m_atomic_order), landing,
                          m_context.atomic_lkey(), id);
  });
}

std::uint16_t Backend::post_write_atomic(net::Position peer, std::size_t word, std::uint64_t value) {
  const std::size_t target = target_index(peer);
  check_atomic(peer, word);
  return post_one_sided(target, WorkRequestID::WRITE_1S, [&](std::uint64_t *landing, WorkRequestID id) {
    // The value is staged in the operation's own landing word: the source of a write must sit in a registered region.
    *landing = value;
    m_read->post_write_word(peer, word, landing, m_context.atomic_lkey(), id);
  });
}

std::uint16_t Backend::post_read(net::Position target, std::size_t word) {
  return target == m_cluster.self() ? post_read_atomic_self(word) : post_read_atomic(target, word);
}

std::uint16_t Backend::post_cas(net::Position target, std::size_t word, std::uint64_t compare, std::uint64_t swap) {
  return target == m_cluster.self() ? post_cas_atomic_self(word, compare, swap)
                                    : post_cas_atomic(target, word, compare, swap);
}

std::uint16_t Backend::post_write(net::Position target, std::size_t word, std::uint64_t value) {
  return target == m_cluster.self() ? post_write_atomic_self(word, value) : post_write_atomic(target, word, value);
}

void Backend::set_completion_handler(std::function<void(const backends::OneSided::Completion &)> handler) {
  m_handler = std::move(handler);
}

std::uint16_t Backend::post_read_atomic_self(std::size_t word) {
  check_atomic(m_cluster.self(), word);
  return post_one_sided(BaseContext::SELF_TARGET, WorkRequestID::ATOMIC_READ,
                        [&](std::uint64_t *landing, WorkRequestID id) {
                          m_read->post_read_word(m_cluster.self(), word, landing, m_context.atomic_lkey(), id);
                        });
}

std::uint16_t Backend::post_cas_atomic_self(std::size_t word, std::uint64_t compare, std::uint64_t swap) {
  check_atomic(m_cluster.self(), word);
  return post_one_sided(BaseContext::SELF_TARGET, WorkRequestID::ATOMIC_CAS,
                        [&](std::uint64_t *landing, WorkRequestID id) {
                          m_read->post_cas_word(m_cluster.self(), word, to_device(compare, m_atomic_order),
                                                to_device(swap, m_atomic_order), landing, m_context.atomic_lkey(), id);
                        });
}

std::uint16_t Backend::post_write_atomic_self(std::size_t word, std::uint64_t value) {
  check_atomic(m_cluster.self(), word);
  return post_one_sided(BaseContext::SELF_TARGET, WorkRequestID::WRITE_1S,
                        [&](std::uint64_t *landing, WorkRequestID id) {
                          *landing = value;  // \see post_write_atomic
                          m_read->post_write_word(m_cluster.self(), word, landing, m_context.atomic_lkey(), id);
                        });
}

std::uint64_t Backend::atomic_scratch(std::size_t slot) const {
  if (slot >= BaseContext::ATOMIC_SCRATCH_WORDS) {
    throw LogicError(ErrorCode::OUT_OF_RANGE, "Scratch index outside the one-sided atomic scratch plane");
  }
  return *m_context.scratch_word(slot);
}

namespace {
/** The plane's operation a work request kind is, for the completion handler. */
backends::OneSided::Op op_of(WorkRequestID::Type kind) {
  if (kind == WorkRequestID::WRITE_1S) {
    return backends::OneSided::Op::WRITE;
  }
  if (kind == WorkRequestID::ATOMIC_CAS) {
    return backends::OneSided::Op::CAS;
  }
  return backends::OneSided::Op::READ;
}
}  // namespace

/** Every drain counts itself in `Stats::send_drains` and resets the posts-since-drain count, whichever call ran it. */
std::size_t Backend::drain_send_cq() {
  std::size_t reported = 0;
  ++m_stats.send_drains;
  m_posts_since_drain = 0;
  m_context.send_cq().poll(
      [&](const ibv_wc &completion) {
        const WorkRequestID id(completion.wr_id);
        switch (id.type()) {
          case WorkRequestID::SEND:
          case WorkRequestID::RETX: complete_send_wc(completion); return;
          case WorkRequestID::ATOMIC_READ:
          case WorkRequestID::ATOMIC_CAS:
          case WorkRequestID::WRITE_1S: complete_one_sided_wc(completion, reported); return;
          case WorkRequestID::READ: complete_passive_read_wc(completion, id); return;
          default: return;
        }
      },
      false);
  return reported;
}

void Backend::complete_one_sided_wc(const ibv_wc &completion, std::size_t &reported) {
  if (m_one_sided_outstanding > 0) {
    --m_one_sided_outstanding;
  }

  const OneSidedCompletion reaped = reap_one_sided_wc(completion);
  if (reaped.live && !reaped.ok && reaped.target != BaseContext::SELF_TARGET) {
    // The ring's target is the peer's position: a failed one-sided verb names it dead.
    mark_unreachable(net::Position{static_cast<std::uint16_t>(reaped.target)});
  }

  if (!reaped.live) {
    // The ring holds this operation no more: its slot was released already, or the completion names none. It is
    // reported to nobody, since its landing word is not a result.
    finish_one_sided(reaped);
    return;
  }

  if (m_awaited_slot.has_value() && reaped.slot == *m_awaited_slot) {
    // The slot is freed before the wait returns. The landing word still holds the result, since nothing posts before
    // the caller reads it.
    finish_one_sided(reaped);
    m_awaited_ok = reaped.ok;
    m_awaited_done = true;
    return;
  }

  if (m_handler) {
    // The handler runs before the slot is freed, so the landing word it reads cannot have gone to a new post in the
    // meantime. A handler may post.
    m_handler({.slot = reaped.slot, .op = op_of(reaped.kind), .ok = reaped.ok});
    ++reported;
  }
  finish_one_sided(reaped);
}

void Backend::complete_passive_read_wc(const ibv_wc &completion, const WorkRequestID &id) {
  if (completion.status != IBV_WC_SUCCESS) {
    // A passive read that failed names the RC pair's peer dead.
    if (const auto peer = m_read->position_of_qpn(completion.qp_num); peer.has_value()) {
      mark_unreachable(*peer);
    }
  }

  if (m_awaited_read.has_value() && id.queue_index() == *m_awaited_read) {
    m_awaited_read_ok = completion.status == IBV_WC_SUCCESS;
    m_awaited_read_done = true;
    return;
  }

  // No RemoteMemory::read is waiting for this ticket: a caller's bug, counted.
  ++m_stats.foreign_completions;
  Logger::get().debug("RDMA: a passive READ completion (slot {}) that no RemoteMemory::read awaits; counted",
                      id.queue_index());
}

namespace {
/** The RDMA capability blob: the default port's image (20 bytes), the atomic capability, the port's link layer, then
 * the arena geometry as four big-endian 16-bit numbers (30 bytes in all). */
constexpr std::size_t RDMA_BLOB_SIZE = net::RdmaPort::serialized_size + 2 + (std::size_t{4} * 2);

/** Where the geometry's four 16-bit numbers sit in the blob: slot_bytes, receive_slots, send_slots, landing_slots. */
constexpr std::size_t SLOT_BYTES_AT = net::RdmaPort::serialized_size + 2;
constexpr std::size_t RECEIVE_SLOTS_AT = SLOT_BYTES_AT + 2;
constexpr std::size_t SEND_SLOTS_AT = SLOT_BYTES_AT + 4;
constexpr std::size_t LANDING_SLOTS_AT = SLOT_BYTES_AT + 6;
constexpr std::size_t U16_MAX = 0xFFFFU;

/**
 * Writes one of a geometry's numbers into the blob, big-endian in 16 bits (\see net::wire::put_u16).
 * \throws `ConfigError` (`invalid-option`) when the number does not fit 16 bits.
 */
void put_geometry_number(std::vector<std::uint8_t> &out, std::size_t offset, std::size_t value, const char *field) {
  if (value > U16_MAX) {
    throw ConfigError(ErrorCode::INVALID_OPTION,
                      fmt::format("RDMA: Options::arena.{} of {} does not fit the record's 16 bits", field, value));
  }
  net::wire::put_u16(out, offset, static_cast<std::uint16_t>(value));
}
}  // namespace

Entry Backend::registry_entry() {
  return Entry{
      .kind = Kind::RDMA,
      .name = "RDMA",
      .one_process_per_host = false,
      .supported = [](const system::System &system) { return system.interface().is_rdma_supported(); },
      .addressable = [](const system::System & /*local*/,
                        std::span<const system::RemoteSystem> /*remotes*/) { return true; },
      .make = [](const BackendContext &context) -> std::unique_ptr<backends::Backend> {
        return std::make_unique<Backend>(context.cluster, context.interface, context.options.rdma_multicast,
                                         context.options.power_level == async::Policy::AUTO
                                             ? async::Policy::HIGH_THROUGHPUT
                                             : context.options.power_level,
                                         context.options.queue, context.options.arena);
      },
      .capabilities = [](const system::LocalSystem &local, const BackendOptions &options) -> std::vector<std::uint8_t> {
        if (!local.interface().is_rdma_supported()) {
          return {};
        }

        // The port's image, then the atomic capability and the link layer, one byte each.
        std::vector<std::uint8_t> out(RDMA_BLOB_SIZE, 0);
        local.interface().default_rdma_port().serialize(
            std::span<std::uint8_t, net::RdmaPort::serialized_size>(out.data(), net::RdmaPort::serialized_size));
        out[net::RdmaPort::serialized_size] = local.interface().is_rdma_atomic_supported() ? 1 : 0;
        out[net::RdmaPort::serialized_size + 1] = local.interface().is_ethernet_active() ? 1 : 0;

        put_geometry_number(out, SLOT_BYTES_AT, options.arena.slot_bytes, "slot_bytes");
        put_geometry_number(out, RECEIVE_SLOTS_AT, options.arena.receive_slots, "receive_slots");
        put_geometry_number(out, SEND_SLOTS_AT, options.arena.send_slots, "send_slots");
        put_geometry_number(out, LANDING_SLOTS_AT, options.arena.landing_slots, "landing_slots");
        return out;
      },
      .parse_capabilities =
          [](system::RemoteSystem &remote, std::span<const std::uint8_t> bytes) {
            if (bytes.size() != RDMA_BLOB_SIZE) {
              throw ConfigError(
                  ErrorCode::PEER_RECORD,
                  fmt::format("RDMA capability blob: expected {} bytes, got {}", RDMA_BLOB_SIZE, bytes.size()));
            }

            std::array<std::uint8_t, net::RdmaPort::serialized_size> image{};
            std::copy_n(bytes.begin(), image.size(), image.begin());
            remote.interface().add_rdma_port(
                net::RdmaPort::deserialize(std::span<std::uint8_t, net::RdmaPort::serialized_size>(image)));
            remote.interface().set_rdma_atomic(bytes[net::RdmaPort::serialized_size] != 0);
            remote.interface().set_ethernet_active(bytes[net::RdmaPort::serialized_size + 1] != 0);
            remote.set_arena_geometry(mem::ArenaGeometry{.slot_bytes = net::wire::get_u16(bytes, SLOT_BYTES_AT),
                                                         .receive_slots = net::wire::get_u16(bytes, RECEIVE_SLOTS_AT),
                                                         .send_slots = net::wire::get_u16(bytes, SEND_SLOTS_AT),
                                                         .landing_slots = net::wire::get_u16(bytes, LANDING_SLOTS_AT)});
          }};
}

}  // namespace commpass::backends::rdma
