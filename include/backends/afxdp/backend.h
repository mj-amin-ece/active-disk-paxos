#pragma once

#include "backends/backend.h"
#include "backends/multicast_by_port.h"
#include "backends/offload.h"
#include "backends/registry.h"
#include "queue_set.h"
#include "socket.h"
#include "system/nic/network_interface.h"
#include "umem.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

/*
 * The AF_XDP backend (layer 7, backends): one UMEM and one socket per queue of the instance's queue set. The set is
 * queue 0, steered by the port's ntuple rule, on a NIC that steers; every RX queue on one that does not. The
 * instance's redirect program in the dispatcher sends each frame to the socket of its queue. A send forms the
 * Ethernet, IP and UDP headers in the frame and puts it on the first socket's TX ring; a receive is the sockets'
 * round-robin poll. The registry constructs it when every node has XDP and AF_XDP and the cluster addresses it: one
 * process per queue set.
 */

namespace test_support {
struct AfxdpAccess;
}  // namespace test_support

namespace commpass::backends::afxdp {

class Backend : public backends::Backend {
  friend class Socket;  // the socket builds the frames this backend owns (frame_for, consumed: the base's protected
                        // half)
  friend struct ::test_support::AfxdpAccess;  // the socket and the pool, for the test of the refusal path
                                              // (tests/support/afxdp_access.h)
 private:
  system::Cluster &m_cluster;
  system::NetworkInterface &m_interface;
  afxdp::Umem m_umem;

  /** The queues this instance binds, resolved from the request against the NIC's steering and queue count. */
  afxdp::QueueSet m_queue_set;

  /** One socket per queue of the set over the one UMEM: the first drives the UMEM's rings and sends, the others
   * receive. */
  std::vector<std::unique_ptr<afxdp::Socket>> m_sockets;

  /** The readiness descriptor over several sockets: an epoll set of theirs (-1 with one socket, whose descriptor is the
   * readiness). */
  int m_epoll{-1};

  /** The socket the next poll starts from: the sockets are served round-robin. */
  std::size_t m_next_socket{0};

  /**
   * The frame currently handed to a receive callback (its base in the UMEM; UINT64_MAX outside a callback), and
   * whether the callback sent it or took it. A frame put on the TX ring belongs to the TX ring until its completion
   * returns it to the pool; a taken one belongs to its holder. The receiving socket must not re-post either to its
   * fill ring. The flags are the backend's, not the delivering socket's: every send goes through the first socket
   * while a frame arrives on any socket of the set.
   */
  std::uint64_t m_rx_frame_in_callback{UINT64_MAX};
  bool m_rx_frame_sent{false};
  bool m_rx_frame_taken{false};

  /** The interface's MTU and the payload one frame carries to the wire under it. \see afxdp::payload_limit */
  unsigned m_mtu;
  std::size_t m_payload_limit;

  /** The location of the ntuple rule when the NIC steers this process's port to the socket's queue; removed at
   * destruction. */
  std::optional<unsigned> m_steering_location;

  /** What the limit is, formatted once: create_packet must not allocate or query the interface per packet. */
  std::string m_limit_where;

  /** This process's port, in every frame as the source. */
  std::uint16_t m_port;

  /** The cluster-wide decision by the peers' ports: the broadcast frame, or one frame per peer at its own port. */
  MulticastByPort m_multicast;

  /** The interface's dispatcher (BackendContext::dispatcher), kept for the offload after the redirect program's
   * install. */
  std::function<xdp::Dispatcher &()> m_dispatcher;

  /** The XDP offload over it, built on the first `offload()`. */
  std::unique_ptr<backends::Offload> m_offload;

  /** Install the instance's redirect sub-program (for the frames addressed to `port`, into the socket of their queue)
   * into the interface's dispatcher; \return the XSK map's fd. */
  static int insert_afxdp_program(xdp::Dispatcher &dispatcher, std::uint16_t port);

  /** Reap the sending socket's completions: the frames the kernel finished with go back to the set's pool (a receiving
   * socket calls it for a replacement frame). */
  void reap_completions();

  /**
   * Send `packet` to one destination: the two transmits' common path. The three headers are formed in the frame:
   * Ethernet to `remote_mac`, IPv4 to `remote_ip` with its checksum, UDP from this process's port to the peer's with no
   * checksum. The frame is put on the TX ring; a refused frame is counted.
   * \throws `LogicError` (`foreign-buffer`) when the packet is not a frame of this backend's UMEM.
   * \throws `LogicError` (`held-frame-sent`) when the frame is held by a routine.
   */
  bool send_generic(const net::MacAddress &remote_mac, const net::IpAddress &remote_ip, std::uint16_t remote_port,
                    net::Packet<mem::ViewBuffer> &packet);

 public:
  /** The headers of an AF_XDP frame: Ethernet, IPv4, UDP, then the frame header. */
  using Headers = net::HeadersTuple<net::EthernetHeader, net::IpHeader, net::UdpHeader, net::FrameHeader>;
  using backends::Backend::send;

  /**
   * Build the backend on `interface`: one socket per queue of the resolved set, over the one UMEM. The redirect
   * sub-program is installed into the dispatcher, and a steered set adds the port's ntuple rule. The multicast mode
   * is decided from the peers' ports.
   * \param cluster the discovered cluster (peer index, local identity).
   * \param interface the data interface the socket binds to.
   * \param dispatcher the interface's XDP dispatcher, obtained once here (the facade owns it: one program per
   *        interface, shared with the kernel-side routines). \see BackendContext::dispatcher
   * \param umem_frames UMEM frame count, from `Options::afxdp_umem_frames`: a power of two of at least twice the
   *        default ring size. Half is posted for receive, each socket of the set its share.
   * \param queues the request (SystemConfiguration::queues): empty for the NIC's own set, one queue with steering,
   *        every queue without.
   * \param arena the slot geometry; its slot may exceed neither the UMEM frame nor the MTU.
   * \throws `ConfigError` (`queues`) when the request cannot be honoured on this NIC (\see resolve_queue_set), or the
   *         NIC refused the steering rule.
   * \throws `ConfigError` (`invalid-option`) when the slot exceeds the UMEM frame.
   * \throws `ConfigError` (`slot-exceeds-mtu`) when the slot exceeds the MTU.
   * \throws `EnvironmentError` (`socket-setup`) when the readiness set over several sockets cannot be built.
   */
  Backend(system::Cluster &cluster, system::NetworkInterface &interface,
          const std::function<xdp::Dispatcher &()> &dispatcher, int umem_frames, std::span<const unsigned> queues = {},
          const mem::ArenaGeometry &arena = {});

  /** The XDP offload over the interface's dispatcher (the kernel-side routines run before the redirect). */
  [[nodiscard]] backends::Offload *offload() noexcept override;

  /** The queues this instance binds, as resolved at construction. */
  [[nodiscard]] const afxdp::QueueSet &queue_set() const noexcept { return m_queue_set; }

  /** The steering rule's location, when the NIC took one. */
  [[nodiscard]] std::optional<unsigned> steering_location() const noexcept { return m_steering_location; }

  /** Removes the steering rule it installed (a refusal logged at WARNING, never thrown). */
  ~Backend() override;

  /** The registry entry: needs XDP (SKB mode at least) and AF_XDP in the kernel. It addresses one process per queue
   * set, decided from the records (two processes on one host need steered, disjoint sets), on any port. */
  static Entry registry_entry();

  net::Packet<mem::ViewBuffer> create_packet(net::Position peer, std::size_t payload_bytes) override;
  net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_bytes) override;

  bool transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) override;
  bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) override;
  // No multicast object: the AF_XDP backend has no group of its own, so the L2 broadcast of `transmit_broadcast` is
  // its one transmission, and the base's null `multicast()` stands.

  /** Send the frame to every remote in turn at its own port, a frame of the UMEM per remote: the unicast loop. */
  bool send_loop(net::Packet<mem::ViewBuffer> &packet);

  /** Poll the sockets round-robin: one peek of up to `min(max, 32)` descriptors on each, every one released. */
  std::size_t poll(std::size_t max, FrameSink &sink) override;

 protected:
  /** Return the taken UMEM frame (the slot is its index) to the pool; the fill ring takes it at the next poll. */
  void release_slot(std::size_t slot) noexcept override;

 public:
  /** The readiness descriptor: the epoll set over several sockets, the one socket's descriptor otherwise. */
  [[nodiscard]] int readiness_fd() const noexcept override;

  /**
   * Service the fill rings and retry a refused TX wake-up before the loop blocks. \return true while the wake-up stays
   * refused: the loop polls again instead of blocking on replies to frames still in the ring.
   * \see Socket::tx_kick_pending
   */
  bool arm_readiness() override;
};

}  // namespace commpass::backends::afxdp
