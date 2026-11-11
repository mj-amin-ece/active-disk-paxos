#pragma once

#include "backends/rdma/completion_queue.h"
#include "backends/rdma/context/base_context.h"
#include "backends/rdma/queue_pair/ud_queue_pair.h"
#include "mem/arena_geometry.h"
#include "mem/buffered_arena.h"
#include "net/address/rdma_address.h"
#include "system/cluster.h"
#include "system/nic/network_interface.h"

#include <cstdint>
#include <infiniband/verbs.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>

/*
 * The multicast channel (layer 7, backends/rdma): one UD queue pair attached to the cluster's own hardware multicast
 * group on the interface's Ethernet (RoCE) port. One post goes to the address handle of the group for the fabric to
 * replicate. The backend builds it when the cluster-wide decision says so (`multicast_decision.h`) and owns the top
 * slots of the receive area for it; `Multicast::transmit` posts through it.
 */

namespace commpass::backends::rdma {

/**
 * The hardware multicast channel: one UD (unreliable datagram) queue pair attached to the cluster's multicast group,
 * plus one address handle targeting the group.
 *
 * A `multicast()` is one `ibv_post_send` to the group's address handle. The fabric replicates the packet to every
 * attached pair, so the sender's cost does not grow with the cluster.
 *
 * The port: the channel runs on the cluster interface's port, the one the unicast context uses (the same protection
 * domain and memory region, so arena buffers post directly). That port must be an active Ethernet (RoCE) port, where
 * `ibv_attach_mcast` needs no subnet-manager join (the group GID maps to an Ethernet multicast MAC). The channel never
 * picks another port of the device. A native InfiniBand port would need a subnet-manager join (rdma_cm), which this
 * channel does not implement: construction throws there, and the backend takes the unicast loop.
 *
 * A switch with multicast snooping forwards the group's frames only to the ports that reported a listener, so the
 * channel also holds an MLD membership for the group. That is a socket on the cluster interface joined to the
 * group's IPv6 address, which the GID is on the wire. Without it, a snooping switch lets a handful of frames through
 * and drops the stream.
 *
 * Framing: the address handle's source GID index selects RoCE v1 (raw Ethernet frames, ethertype 0x8915; index 0) or
 * RoCE v2 (IPv6/UDP-encapsulated; on mlx5 usually index 1). A switch with multicast snooping may drop the v1 frames
 * and forward the v2 ones. Behind one, a ConnectX-4 Lx (mlx5) delivers nothing with index 0 and everything with index
 * 1. The channel therefore selects the port's first link-local RoCE v2 entry, else its first RoCE v2 entry, else index
 * 0, the only entry populated on mlx4. The receive side (`ibv_attach_mcast`) accepts either framing.
 *
 * The group is the cluster's own. The low four bytes of its GID, which the Ethernet multicast MAC is made of, come
 * from the peer list in position order. So another commpass cluster on the same segment or port sends to another
 * group, and its frames never reach this queue pair. The sender of a frame is its frame header's position; no GID
 * names a sender, and the backend drops a frame naming this node (the group's loopback). \see group_gid
 *
 * Delivery is unreliable and limited to one MTU (minus the 40-byte GRH and the eight-byte frame header) per message.
 * It suits small periodic payloads (heartbeats, notifications), not bulk transfer.
 */
class MulticastChannel {
 public:
  /** RECEIVE-area slots reserved for the multicast QP (the top of the area) under `geometry`: half the area. */
  [[nodiscard]] static constexpr std::size_t receive_slots_of(const mem::ArenaGeometry &geometry) noexcept {
    return BaseContext::multicast_receive_slots_of(geometry.receive_slots);
  }

  /** The group queue pair's send queue depth under `geometry`: the arena's SEND area. \see send_wr */
  [[nodiscard]] static constexpr std::size_t send_wr_of(const mem::ArenaGeometry &geometry) noexcept {
    return geometry.send_slots;
  }

  /** The first arena RECEIVE index the multicast queue pair owns under `geometry`. */
  [[nodiscard]] static constexpr std::size_t first_receive_slot_of(const mem::ArenaGeometry &geometry) noexcept {
    return geometry.receive_slots - receive_slots_of(geometry);
  }

  /** The send queue depth of the group's queue pair: the arena's SEND area, as every send holds one of its slots. A
   * queue 64 deep refuses the posts of a sender that keeps 64 multicast sends outstanding in a burst. */
  [[nodiscard]] std::size_t send_wr() const noexcept { return m_send_wr; }

  /** The RECEIVE-area slots this channel's queue pair owns (the top of the area). */
  [[nodiscard]] std::size_t receive_slots() const noexcept { return m_receive_slots; }

  /** The queue pair number of a multicast datagram: the 24-bit all-ones value the specification reserves for it. */
  static constexpr std::uint32_t MULTICAST_QPN = 0xFFFFFF;

  /** First arena RECEIVE index owned by the multicast queue pair. */
  [[nodiscard]] std::size_t first_receive_slot() const noexcept { return m_arena.receive_slots() - m_receive_slots; }

  /**
   * Create the channel on `port`: a UD queue pair attached to the cluster's multicast group, and the address handle
   * of the group. The group's address is computed from the cluster's endpoints, and a socket joins it so that a
   * snooping switch learns a listener.
   * \param port the cluster interface's port on the device; it must be an active Ethernet (RoCE) port, where
   *        ibv_attach_mcast needs no subnet-manager join. The channel never picks another port of the device.
   * \throws `ConfigError` (`plane-unsupported`) when the port is not an active Ethernet port; the backend then takes
   *         the unicast loop.
   * \throws `EnvironmentError` (`verbs-setup`) when a verbs call fails.
   */
  MulticastChannel(struct ibv_context *context, struct ibv_pd *pd, std::uint32_t lkey, CompletionQueue &send_cq,
                   CompletionQueue &receive_cq, const system::Cluster &cluster, mem::BufferedArena &arena,
                   std::uint8_t port);
  MulticastChannel(const MulticastChannel &) = delete;
  MulticastChannel &operator=(const MulticastChannel &) = delete;
  MulticastChannel(MulticastChannel &&) = delete;
  MulticastChannel &operator=(MulticastChannel &&) = delete;
  ~MulticastChannel();

  /** The local multicast QP's number (receive completions carry it in wc.qp_num). */
  [[nodiscard]] std::uint32_t qpn() const;

  /** The largest payload one multicast send carries: the port's active MTU less the GRH. */
  [[nodiscard]] std::size_t max_payload() const noexcept { return m_max_payload; }

  /**
   * Post one send of `buffer` to the multicast group.
   * \return false when the device refused the post
   * \throws `ConfigError` (`payload-too-large`) when the buffer is above `max_payload`.
   */
  [[nodiscard]] bool post_send(const mem::ViewBuffer &buffer, WorkRequestID id);

  /** (Re-)post arena RECEIVE slot `slot` on the multicast queue pair. \throws `EnvironmentError` (`verbs-post`) when
   * the device refuses the post. */
  void post_receive_slot(std::size_t slot);

  /** How many receive posts the channel made (the tests of the repost's pending bit read it). */
  [[nodiscard]] std::uint64_t reposts() const noexcept { return m_reposts; }

  /** The cluster's group, as joined. \see group_gid */
  [[nodiscard]] const union ibv_gid &group() const noexcept { return m_group_gid; }

  /** Whether the channel holds the group's MLD membership (false when the join was refused: the WARNING at
   * construction). */
  [[nodiscard]] bool membership_held() const noexcept { return m_membership >= 0; }

  /** The group's IPv6 address as text (the GID is the RoCEv2 frames' destination), what the membership joins. */
  [[nodiscard]] static std::string group_address(const union ibv_gid &gid);

  /**
   * The cluster's group GID: the commpass prefix `ff12:601b:636f:6d6d:7061:7373` (link-local scope) and four bytes of
   * FNV-1a over the endpoints in position order. The same on every node of the cluster and different for another
   * list: since the sender is the header's word, the group is what keeps another cluster's frames out.
   * \param endpoints the peer list's endpoints in position order, self included
   */
  [[nodiscard]] static union ibv_gid group_gid(std::span<const system::Endpoint> endpoints) noexcept;

 private:
  mem::BufferedArena &m_arena;
  std::uint32_t m_lkey;
  std::uint64_t m_reposts{0};  // \see reposts

  /** \see max_payload */
  std::size_t m_max_payload;

  /** The cluster's group. \see group_gid */
  union ibv_gid m_group_gid{};

  /** The receive slots of the group (half the receive area) and the depth of its send queue (the send area). \see
   * receive_slots_of, send_wr_of */
  std::size_t m_receive_slots;
  std::size_t m_send_wr;
  UDQueuePair m_qp;
  std::unique_ptr<ibv_ah, decltype(&ibv_destroy_ah)> m_ah;

  /** The socket of the MLD membership (-1 when the join was refused): joined to the group's address on the cluster
   * interface for the channel's life. */
  int m_membership{-1};

  /** Join the group's IPv6 address from a socket on `interface_name`, so the switch learns a listener; a refusal is a
   * WARNING, not a throw. */
  void hold_membership(std::string_view interface_name);
};

}  // namespace commpass::backends::rdma
