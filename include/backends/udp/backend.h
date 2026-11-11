#pragma once

#include "backends/backend.h"
#include "backends/multicast.h"
#include "backends/multicast_by_port.h"
#include "backends/offload.h"
#include "backends/registry.h"
#include "mem/buffered_arena.h"
#include "net/socket.h"
#include "system/cluster.h"

#include <array>
#include <functional>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <sys/socket.h>
#include <utility>
#include <vector>

/*
 * The UDP backend (layer 7, backends): the kernel's UDP socket bound to the port of this process on the data
 * interface, with the arena's slots as its frames. A send is one `sendto` per peer. A multicast is one datagram to
 * the configured group the socket joined, or to the limited broadcast address without one, or one per peer when the
 * peers' ports differ. The decision is `decide_multicast_by_port`, cluster-wide, logged once. A receive is one
 * `recvmmsg` into slots armed once; each datagram is checked against the cluster's endpoints and its frame header
 * before it reaches the loop's sink. The registry constructs it last in priority: every host has it.
 */

namespace test_support {
struct UdpAccess;
}  // namespace test_support

namespace commpass::backends::udp {

class Backend : public backends::Backend, public backends::Multicast {
  friend struct ::test_support::UdpAccess;  // the socket, for the test of run()'s throwing path

 public:
  /** Datagrams per `poll`: one `recvmmsg` of up to this many, into slots armed once. */
  static constexpr std::size_t RECEIVE_SLOTS = 8;

 private:
  system::Cluster &m_cluster;
  mem::BufferedArena m_arena;
  net::Socket m_socket;

  /** The interface's dispatcher, attached on the first kernel-side routine (BackendContext::dispatcher). Empty when the
   * backend was built without one: no offload then. */
  std::function<xdp::Dispatcher &()> m_dispatcher;

  /** The XDP offload over it, built on the first `offload()`. */
  std::unique_ptr<backends::Offload> m_offload;

  /**
   * The UDP port this process listens on: `Options::port`, the same one discovery bound and the discovery record
   * advertised. Peers address this process on it, so several commpass processes can share a host.
   */
  std::uint16_t m_port;

  /** The cluster-wide decision (\see decide_multicast_by_port), the group joined when the mode is GROUP, the interface
   * it was joined on. */
  MulticastByPort m_multicast;
  std::optional<net::IpAddress> m_group;
  unsigned m_ifindex;

  /** The interface, for the steering rule's removal (SystemConfiguration::queues). */
  system::NetworkInterface *m_interface{nullptr};

  /** The port's rule steering to the configured queue, when the NIC took one; removed at destruction. */
  std::optional<unsigned> m_steering_location;

  /** The unicast loop's destinations, the remotes' endpoints: fixed after discovery, built once. */
  std::vector<std::pair<net::IpAddress, std::uint16_t>> m_loop_destinations;

  /**
   * The receive slots and their `recvmmsg` headers, armed once in the constructor. A UDP receive slot is free the
   * moment `deliver` returns (a re-sent received packet is copied by `sendto` synchronously), so the same slots serve
   * every poll. A poll acquires, releases and builds nothing, unless a routine took a frame: then `arm` takes a fresh
   * slot for the armed set.
   */
  std::array<std::size_t, RECEIVE_SLOTS> m_receive_slots{};
  std::array<mmsghdr, RECEIVE_SLOTS> m_msgs{};
  std::array<iovec, RECEIVE_SLOTS> m_iov{};
  std::array<sockaddr_in, RECEIVE_SLOTS> m_from{};

  /** One datagram to `(remote_ip, remote_port)`. Does not touch the arena. */
  bool send_to(const net::IpAddress &remote_ip, std::uint16_t remote_port, net::Packet<mem::ViewBuffer> &packet) const;

  /**
   * Sends the datagram to every destination in turn from one slot. A send slot is released once, whether the sends
   * succeeded, were refused or threw. A refusal is counted per destination.
   * \return false when any destination refused the datagram.
   * \throws `LogicError` (`foreign-buffer`) when the packet is not a slot of this backend's arena.
   * \throws `LogicError` (`held-frame-sent`) when the packet is a receive slot a routine holds.
   */
  bool send_all(std::span<const std::pair<net::IpAddress, std::uint16_t>> destinations,
                net::Packet<mem::ViewBuffer> &packet);

  /** Sends one datagram per remote at its own endpoint: the unicast loop, the mode when the peers' ports differ. */
  bool send_loop(net::Packet<mem::ViewBuffer> &packet);

  /**
   * Sends `packet` to one destination through `send_all`. It is the common path of the transmits to a peer, to the
   * joined group and to the limited broadcast address.
   * \return false when the destination refused the datagram.
   * \throws `LogicError` (`foreign-buffer`) when the packet is not a slot of this backend's arena.
   * \throws `LogicError` (`held-frame-sent`) when the packet is a receive slot a routine holds.
   */
  bool send_one(const net::IpAddress &remote_ip, std::uint16_t remote_port, net::Packet<mem::ViewBuffer> &packet);

  /**
   * One received datagram of `received` bytes from `from`, in the slot armed at `index`: the sender check, the
   * classification, the straggler answer and the delivery to `sink`. The frame delivered has exactly the length its
   * header names. The slot stays armed (it is one of the RECEIVE_SLOTS), unless a routine took the frame and `arm`
   * replaced it. \return 1 when delivered, 0 when dropped.
   */
  std::size_t deliver(std::size_t index, const sockaddr_in &from, std::size_t received, FrameSink &sink);

  /**
   * Arms the receive header at `index` with a fresh slot of the arena's receive pool. It runs at construction, and
   * again when a routine took the frame that landed there: the taken slot is the holder's.
   * \throws `ConfigError` (`capacity`) when every receive slot is held.
   */
  void arm(std::size_t index);

 public:
  /** The headers of a UDP frame: the datagram carries the frame header and the payload. */
  using Headers = net::HeadersTuple<net::FrameHeader>;

  /**
   * Builds the backend on `interface`: binds the data socket to the device and to this process's port, decides the
   * multicast mode and arms the receive slots.
   * \param cluster the discovered cluster (peer index, local identity).
   * \param interface the data interface the socket binds to.
   * \param socket_buffer_bytes requested kernel receive/send buffer size for the data socket, from
   *        `Options::udp_socket_buffer`; `0` leaves the kernel defaults untouched.
   * \param multicast_group the group to join on `interface` and send multicasts to (Options::udp_multicast_group);
   *        unset, the limited broadcast.
   * \param queue the RX queue the port's datagrams are steered to by an ntuple rule (SystemConfiguration::queues);
   *        nullopt: no rule, the NIC's own distribution.
   * \param dispatcher the interface's XDP dispatcher, for the offload; empty when built without one, no offload then.
   * \param arena the slot geometry; its slot may not exceed the interface's MTU.
   * \throws `ConfigError` (`udp-multicast-group`) when the interface refuses the join.
   * \throws `ConfigError` (`slot-exceeds-mtu`) when the slot exceeds the MTU.
   * \throws `ConfigError` (`capacity`) when the arena has fewer receive slots than `RECEIVE_SLOTS` to arm.
   */
  Backend(system::Cluster &cluster, system::NetworkInterface &interface, int socket_buffer_bytes,
          std::optional<net::IpAddress> multicast_group, std::optional<unsigned> queue = std::nullopt,
          std::function<xdp::Dispatcher &()> dispatcher = {}, const mem::ArenaGeometry &arena = {});

  /** The XDP offload over the interface's dispatcher (the kernel-side routines run before the socket); null when the
   * backend was built without a dispatcher. */
  [[nodiscard]] backends::Offload *offload() noexcept override;

  /** The steering rule's location, when the configuration named a queue and the NIC took the rule. */
  [[nodiscard]] std::optional<unsigned> steering_location() const noexcept { return m_steering_location; }

  /** Leaves the group it joined (a refusal logged at DEBUG, never thrown). */
  ~Backend() override;

  /** The cluster-wide multicast decision and its reason, as logged at construction. */
  [[nodiscard]] const MulticastByPort &multicast_decision() const noexcept { return m_multicast; }

  // The multicast capability (backends::Multicast): the joined group or the unicast loop as the object; the limited
  // broadcast is `transmit_broadcast` itself, so the object is null then. The base's `multicast(packet)` and
  // `multicast<T>` stay visible beside the accessor.
  using backends::Backend::multicast;

  [[nodiscard]] backends::Multicast *multicast() noexcept override {
    return m_multicast.mode == MulticastMode::BROADCAST ? nullptr : this;
  }

  /** True with the joined group (its members alone receive); false on the unicast loop. */
  [[nodiscard]] bool is_group() const noexcept override { return m_multicast.mode == MulticastMode::GROUP; }

  /** One datagram to the group the socket joined (GROUP), or one per peer when the peers' ports differ (UNICAST_LOOP);
   * the limited broadcast otherwise (\see Multicast::transmit). */
  bool transmit(net::Packet<mem::ViewBuffer> &packet) override;

  /** The registry entry: UDP needs nothing of a host and addresses any cluster. */
  static Entry registry_entry();

  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t payload_bytes) override;
  net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_bytes) override;

  bool transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) override;
  bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) override;

  /** One `recvmmsg(MSG_DONTWAIT)` of up to `min(max, RECEIVE_SLOTS)` datagrams into the armed slots, each delivered
   * through `deliver`. */
  std::size_t poll(std::size_t max, FrameSink &sink) override;

 protected:
  /** Returns the taken slot to the arena's receive pool. */
  void release_slot(std::size_t slot) noexcept override;

 public:
  /** The data socket's descriptor. */
  [[nodiscard]] int readiness_fd() const noexcept override;

  /**
   * `BALANCED`: the loop keeps polling for its grace after an event before it blocks on the socket. A request-reply
   * exchange is then served by polls, not by one wake-up per message; an idle node blocks within the grace.
   */
  [[nodiscard]] async::Policy idle_policy() const noexcept override;
};

}  // namespace commpass::backends::udp
