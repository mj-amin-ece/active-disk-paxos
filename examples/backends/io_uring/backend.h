#pragma once

#include "backends/backend.h"
#include "backends/registry.h"
#include "mem/buffered_arena.h"
#include "net/header/frame_header.h"
#include "net/header/headers.h"
#include "net/socket.h"
#include "system/cluster.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <liburing.h>
#include <netinet/in.h>
#include <string_view>
#include <sys/socket.h>
#include <utility>
#include <vector>

/*
 * The io_uring example backend: UDP over a ring, built outside the library from the installed headers alone and
 * registered by the program (`register.h`). It shows that a backend can be plugged in from outside the library. It is
 * also the one shipped backend whose sends and receives both complete on one ring, with one descriptor to wait on. A
 * device-driven backend (DOCA's progress engine) works the same way.
 * - A send is a `sendmsg` submission whose completion releases the arena's slot.
 * - A receive is a `recvmsg` submission over a RECEIVE slot, re-posted after the frame was delivered.
 * - `poll` reaps the completion ring.
 * - `readiness_fd` is an eventfd the ring signals.
 *
 * It has no multicast object (a multicast is the unicast loop), no remote memory, no one-sided plane and no offload.
 */

/** The io_uring example backend and its registration. */
namespace examples::uring {

using namespace commpass;  // the library's names unqualified, as every example's

/**
 * UDP over an io_uring ring. The port is the process's (`Options::port`, the one discovery bound). The datagrams
 * carry the frame header alone (the UDP backend's headers). Stragglers and foreign bytes are counted and dropped as
 * the UDP backend counts them. A re-sent received frame (an ack) is copied into a send slot: a submitted buffer must
 * hold until its completion, and the receive slot is re-posted for the next datagram.
 */
class Backend final : public backends::Backend {
 public:
  /** The kind's name: what the records, the logs and `--backend io_uring` spell. */
  static constexpr std::string_view NAME = "IO_URING";

  /** The kind: the name's hash. It is a constant of the header, so a registration before main needs no initialisation
   * order. */
  static constexpr backends::Kind KIND{NAME};

  /** The submission ring's entries (the kernel sizes the completion ring at twice that). */
  static constexpr unsigned RING_ENTRIES = 256;

  /** `recvmsg` submissions kept outstanding, one RECEIVE slot each. */
  static constexpr std::size_t POSTED_RECEIVES = 64;

  /** Sends that may be in flight at once (a broadcast is one per peer). */
  static constexpr std::size_t SEND_OPS = RING_ENTRIES / 2;

  /** The headers of a datagram: the frame header alone, as the UDP backend's. */
  using Headers = net::HeadersTuple<net::FrameHeader>;

  /**
   * Binds the socket to the node's port, sets up the ring, registers the eventfd with it and posts the receives.
   * \param cluster the discovered cluster (the peers' endpoints, this node's port).
   * \param interface the data interface the socket binds to.
   * \param socket_buffer_bytes `Options::udp_socket_buffer`: the socket's buffers, 0 for the kernel's default.
   * \param arena the geometry of the arena the slots come from.
   * \throws `ConfigError` (`slot-exceeds-mtu`) when a slot of `arena` is larger than the interface's MTU.
   * \throws `EnvironmentError` (`socket-io`) when the ring or the eventfd cannot be set up, or no ring entry is free
   * for a posted receive.
   */
  Backend(system::Cluster &cluster, system::NetworkInterface &interface, int socket_buffer_bytes,
          const mem::ArenaGeometry &arena = {});
  Backend(const Backend &) = delete;
  Backend &operator=(const Backend &) = delete;
  Backend(Backend &&) = delete;
  Backend &operator=(Backend &&) = delete;

  /** Tears the ring and the eventfd down; the submissions in flight are cancelled by the ring's exit. */
  ~Backend() override;

  /** The registry entry: the name, no blob, any cluster. `supported` is the local kernel's ring probe; a remote is
   * taken at its word, since it probes itself. */
  static backends::Entry registry_entry();

  /** Whether this kernel sets up a ring of `RING_ENTRIES` (probed once per process, cached). */
  static bool kernel_has_io_uring() noexcept;

  /** Sets up a ring of `entries` and tears it down again. Returns false when the kernel refuses (no io_uring, a policy,
   * or `entries` of 0). */
  static bool probe(unsigned entries) noexcept;

  /** Creates the same packet as the other overload: a datagram's headers name no peer, and the address goes with the
   * submission. */
  net::Packet<mem::ViewBuffer> create_packet(net::Position /*peer*/, std::size_t payload_bytes) override;

  /** Creates a packet over a free SEND slot: the frame header zeroed, room for `payload_bytes` after it. */
  net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_bytes) override;

  /**
   * Submits one `sendmsg` to the peer's endpoint; its completion releases the SEND slot.
   * \return false when no send operation or no ring entry is free now
   * \throws `LogicError` (`foreign-buffer`) when `packet` is not of this backend's arena.
   * \throws `LogicError` (`held-frame-sent`) when a routine holds the frame's receive slot.
   * \throws `EnvironmentError` (`socket-io`) when the submit fails.
   */
  bool transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) override;

  /** Submits one `sendmsg` per peer on the same slot (the unicast loop); the last completion releases the slot. */
  bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) override;

  /** Reaps the completions until `max` frames were delivered or none is left. A receive completion is classified and
   * delivered, then its slot is re-posted. A send completion releases its slot. */
  std::size_t poll(std::size_t max, backends::FrameSink &sink) override;

 protected:
  /** Returns the taken slot to the arena's receive pool. */
  void release_slot(std::size_t slot) noexcept override {
    m_arena.release<mem::BufferedArena::BufferType::RECEIVE>(slot);
  }

 public:
  /** The eventfd the ring signals on every completion. A send's own is included: a wake without a frame, which the
   * loop waits through. */
  [[nodiscard]] int readiness_fd() const noexcept override { return m_eventfd; }

  /** Hands the pending submissions to the kernel. Returns true when a completion is already queued. */
  bool arm_readiness() override;

  /** Drains the eventfd. */
  void acknowledge_readiness() override;

  /** `BALANCED`, as the UDP backend's: the loop polls for its grace after an event before it blocks. */
  [[nodiscard]] async::Policy idle_policy() const noexcept override { return async::Policy::BALANCED; }

 private:
  /** What a completion's user data names: a posted receive or a send in flight, by index. */
  enum class OpKind : std::uint64_t { RECEIVE = 1, SEND = 2 };

  /** A posted receive: its RECEIVE slot and the kernel-facing structures that must hold until the completion. */
  struct Receive {
    std::size_t slot{0};
    iovec iov{};
    msghdr hdr{};
    sockaddr_in from{};
  };

  /** A send in flight: its slot and the structures that hold until the completion; `busy` while submitted. */
  struct Send {
    bool busy{false};
    std::size_t slot{0};
    iovec iov{};
    msghdr hdr{};
    sockaddr_in to{};
  };

  system::Cluster &m_cluster;
  mem::BufferedArena m_arena;
  net::Socket m_socket;
  std::uint16_t m_port;
  struct io_uring m_ring{};
  int m_eventfd{-1};
  std::array<Receive, POSTED_RECEIVES> m_receives{};
  std::array<Send, SEND_OPS> m_sends{};

  /** Outstanding sends per SEND slot: the slot is released when the count returns to zero. */
  std::vector<std::uint16_t> m_outstanding;

  /** The unicast loop's destinations, the remotes' endpoints, built once. */
  std::vector<std::pair<net::IpAddress, std::uint16_t>> m_loop_destinations;

  /** Submissions prepared and not yet handed to the kernel. */
  unsigned m_pending{0};

  /**
   * Prepares the receive of `index` on its slot.
   * \throws `EnvironmentError` (`socket-io`) when the ring has no free entry.
   */
  void post_receive(std::size_t index);

  /**
   * Hands the prepared submissions to the kernel.
   * \throws `EnvironmentError` (`socket-io`) when the submit fails.
   */
  void submit();

  /**
   * Prepares one `sendmsg` submission of `packet` to `address:port`; a received frame is copied into a SEND slot first.
   * A refusal leaves the caller's own SEND slot acquired: the caller releases it once. \see release_unsent
   * \return false when no send operation or no ring entry is free now (counted in `send_drops`)
   * \throws `LogicError` (`foreign-buffer`) when `packet` is not of this backend's arena.
   * \throws `LogicError` (`held-frame-sent`) when a routine holds the frame's receive slot.
   */
  bool submit_send(const net::IpAddress &address, std::uint16_t port, net::Packet<mem::ViewBuffer> &packet);

  /**
   * Gives the SEND slot of `packet` back to the pool when no submitted send uses it. Called after a refused send, and
   * after a broadcast that some peer refused: the slot is released once, however many peers refused. A received
   * frame is left alone, since its slot belongs to the ring.
   */
  void release_unsent(const net::Packet<mem::ViewBuffer> &packet);

  /** Handles a send's completion: frees the operation and releases the slot on its last outstanding send. A failed
   * send is counted in `send_drops`. */
  void complete_send(std::size_t index, int result);

  /**
   * Puts a fresh arena slot under a receive whose frame a routine took.
   * \throws `ConfigError` (`capacity`) when every receive slot is held.
   */
  void replace_taken_slot(Receive &receive);

  /**
   * Classifies the `received` bytes in `receive`'s slot, as the UDP backend's `deliver` does. A frame from the member
   * its header names reaches the sink. A late discovery hello is answered. Anything else is counted and dropped.
   * \return 1 when a frame reached the sink, 0 otherwise
   * \throws `ConfigError` (`capacity`) when the routine took the frame and every receive slot is held.
   */
  std::size_t deliver(Receive &receive, std::size_t received, backends::FrameSink &sink);

  /**
   * Handles a receive's completion: delivers the datagram (`deliver`) or counts its error, then re-posts the slot.
   * \return 1 when a frame reached the sink
   * \throws `ConfigError` (`capacity`) when the routine took the frame and every receive slot is held.
   * \throws `EnvironmentError` (`socket-io`) when the ring has no free entry for the re-post.
   */
  std::size_t complete_receive(std::size_t index, int result, backends::FrameSink &sink);
};

}  // namespace examples::uring
