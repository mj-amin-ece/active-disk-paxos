#pragma once

#include "backends/multicast.h"
#include "backends/offload.h"
#include "backends/one_sided.h"
#include "mem/arena_geometry.h"
#include "meta/payload_tag.h"
#include "net/address/ip_address.h"
#include "net/frame.h"
#include "net/header/ethernet_header.h"
#include "net/header/frame_header.h"
#include "net/header/ip_header.h"
#include "net/packet.h"
#include "net/position.h"
#include "utils/error.h"
#include "utils/fnv.h"
#include "utils/logger.h"
#include "utils/policy.h"

#include <atomic>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstdint>
#include <fmt/format.h>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

/*
 * The backend contract (layer 7, backends): what every backend implements to carry frames between the cluster's
 * positions. It builds packets in its own memory and has three transmits: one peer, every peer, the network's
 * fan-out. Its non-blocking receive hands frames to the loop's sink. It offers four capabilities, each as an object or
 * null: the multicast, the remote memory, the one-sided plane, the offload. It keeps counters, and the registry
 * constructs it from a kind and the per-backend options. The facade owns one backend, chosen through
 * `backends/registry.h`, and the loop drives it; `udp/`, `afxdp/` and `rdma/` implement it.
 */

namespace commpass::backends {

/**
 * A backend's identity: the 32-bit FNV-1a of its registered name, the payload tag's hash. A kind needs no
 * enumerator in the core: a program registers a backend under a name (`backends/registry.h`) and names it by that
 * name here. The three shipped names keep their constants, so a program spells `Kind::UDP`, `Kind::AFXDP` and
 * `Kind::RDMA`. The discovery record carries the id with a backend's capability blob (`system/record.h`). The
 * examples' `backend=` words read `to_string`, which is the registered name read back from the process table.
 */
struct Kind {
  std::uint32_t id;

  /** The kind named `name`: its hash. The name is the contract, case included ("AF_XDP", not "afxdp"). */
  constexpr explicit Kind(std::string_view name) noexcept : id(utils::fnv1a_32(name)) {}

  /** The kind of an id read from the wire (the record's reader). */
  [[nodiscard]] static constexpr Kind from_id(std::uint32_t id) noexcept {
    Kind kind{""};
    kind.id = id;
    return kind;
  }

  static const Kind UDP;    ///< "UDP": no bypass, a UDP socket
  static const Kind AFXDP;  ///< "AF_XDP": an AF_XDP socket on the interface's queue (needs XDP in SKB mode at least)
  static const Kind RDMA;   ///< "RDMA": the NIC's RDMA verbs

  constexpr auto operator<=>(const Kind &) const noexcept = default;
};

inline constexpr Kind Kind::UDP{"UDP"};
inline constexpr Kind Kind::AFXDP{"AF_XDP"};
inline constexpr Kind Kind::RDMA{"RDMA"};

/**
 * The kind's name as the options, the logs and the records spell it ("UDP", "AF_XDP", "RDMA", a plug-in's
 * registered name), read from the process table (`Registry::builtin()`). "kind#<8 hex digits>" for an id nothing
 * registered. Defined with the registry.
 */
[[nodiscard]] std::string to_string(Kind kind);

/**
 * Whether the RDMA backend attaches a hardware multicast group on the cluster interface's port, or always takes the
 * unicast loop (OFF). AUTO attaches the group when the port is an active Ethernet/RoCE port, else takes the unicast
 * loop and logs it.
 * \see Options::rdma_multicast, rdma::Backend::multicast_status
 */
enum class RdmaMulticast { AUTO, OFF };

/** The per-backend knobs of Options, as the registry hands them to a factory. The doc of each is on Options. */
struct BackendOptions {
  /** The arena's geometry (Options::arena): the slot size and the pools the arena-based backends build from, the
   * bound UDP and AF_XDP check against the MTU, what RDMA's blob carries. */
  mem::ArenaGeometry arena{};

  /** The UDP backend's kernel socket buffers, in bytes. The default repeats that of `Options::udp_socket_buffer`, which
   * is the source: this layer may not include `commpass/options.h`. The facade writes the option over it. */
  int udp_socket_buffer{16 * 1024 * 1024};

  /** The frames of the AF_XDP UMEM; half of them stay posted on the fill ring. The default repeats that of
   * `Options::afxdp_umem_frames`, which is the source, as for the socket buffers. */
  int afxdp_umem_frames{4096};

  /** Whether the RDMA backend joins a hardware multicast group (Options::rdma_multicast): AUTO decides by the port. */
  RdmaMulticast rdma_multicast{RdmaMulticast::AUTO};

  /** The UDP backend's multicast group (Options::udp_multicast_group): joined and sent to when set, the limited
   * broadcast otherwise. */
  std::optional<net::IpAddress> udp_multicast_group{std::nullopt};

  /** The NIC RX queue steered to this process (SystemConfiguration::queues): the UDP rule's queue, the RDMA receive
   * completion vector; AF_XDP resolves `queues`, the list, into its set. `nullopt`: the backend's default (queue 0, no
   * UDP rule). */
  std::optional<unsigned> queue{std::nullopt};

  /** The queues the program asked for (SystemConfiguration::queues as given): what the AF_XDP backend resolves into
   * its queue set. */
  std::vector<unsigned> queues;

  /** The power level (SystemConfiguration::power_level): the RDMA backend's idle policy, HIGH_THROUGHPUT under AUTO. */
  async::Policy power_level{async::Policy::AUTO};
};

/**
 * Where `Backend::poll` delivers: one virtual call per frame, the loop's dispatch. The frame references the
 * backend's memory and is valid until the call returns.
 */
class FrameSink {
 public:
  virtual ~FrameSink() = default;

  /** One received frame, valid until this call returns: the loop's dispatch runs the routines registered for its tag.
   */
  virtual void operator()(net::Frame<> &frame) = 0;
};

/** A type the typed `send` and `multicast` copy into a packet: anything but a reference, a pointer or a buffer. */
template<typename T>
concept Sendable = !std::is_reference_v<T> && !std::is_pointer_v<T> && !mem::Buffer<T>;

class RemoteMemory;

/**
 * The backend contract is the transport every backend has, and four capabilities reached by object or null:
 * `multicast()`, `remote_memory()`, `one_sided()`, `offload()`. The transport is the packets it builds in its own
 * memory, the transmits, and the non-blocking receive the loop drives. No method of this class throws "not
 * supported". A caller asks for the object and reads its absence, or goes through the facade's accessors, which
 * throw `ConfigError` (`plane-unsupported`).
 */
class Backend : public net::SlotOwner {
 public:
  /** How the typed `send` and `multicast` copy an object into a packet's body; `copy_into` by default. */
  template<typename T>
  using CopyFunction = std::function<void(T &, const T &)>;

  /**
   * The conditions the backend met and survived: what the receive paths dropped on the data port (the bootstrap
   * stragglers and the foreign bytes), and a completion nobody awaited. Also the transmits the backend refused, the
   * completions that failed and the receives in error. A struct of counters the loop thread reads; `Commpass::run()`
   * logs it at its return. The generated exception map lists them (`analysis/exceptions/conditions.md`).
   */
  struct Stats {
    /** A bootstrap straggler: a late discovery hello or an exchange retransmit on the data port, which the data plane
     * shares with the bootstrap; counted, never delivered. */
    std::uint64_t stragglers{0};

    /** A foreign datagram: bytes on the data port that are no frame of this cluster; counted, never delivered. No
     * frame header, a length past the bytes received, a sender outside the cluster or not the endpoint's. */
    std::uint64_t foreign{0};

    /** A foreign completion (RDMA): the completion of a passive READ that no `RemoteMemory::read` is waiting for, a
     * caller's bug; counted. */
    std::uint64_t foreign_completions{0};

    /** RDMA: how many times the send completion queue was drained. A drain runs at the head of a post once per batch
     * of posts, or when a pool is low. A poll drains on every poll while a one-sided operation is outstanding, and
     * once in the first idle poll after a post. The blocking verbs drain too. */
    std::uint64_t send_drains{0};

    /** Transmits the backend refused now: EAGAIN, ENOBUFS or a routing error on UDP, a full TX ring on AF_XDP, a
     * refused post on RDMA. The frame is dropped, the slot freed, `send` returns false. */
    std::uint64_t send_drops{0};

    /** RDMA send or re-send completions with an error status: the slot freed, the peer marked unreachable. */
    std::uint64_t send_errors{0};

    /** Receive completions with an error status (RDMA) or receive syscall errors the loop recovered from (UDP): the
     * slot re-posted, nothing delivered. */
    std::uint64_t receive_errors{0};

    /** Peers marked unreachable by a completion (not by the application). */
    std::uint64_t unreachable_marks{0};

    /** AF_XDP: TX wake-ups the kernel refused (`EAGAIN`, `EBUSY`, `ENOBUFS`, `ENETDOWN`), which the socket retries at
     * its next poll or before the loop blocks, at most every 100 us. `EBUSY` means the device dropped the frames; the
     * others leave them in the ring for the retry. */
    std::uint64_t tx_wakeups_refused{0};

    /** AF_XDP: the fill ring's wake-ups sent (a `recvfrom`) when the kernel asked for one after a refill. The kernel
     * stopped receiving for want of frames and waits to be told the ring is full again. */
    std::uint64_t rx_wakeups{0};

    /** A Held destroyed off the loop thread: the slot not released, counted and logged at exit. */
    std::uint64_t leaked_releases{0};
  };

 protected:
  /** This node's position: the sender every frame this backend sends names. */
  net::Position m_self;

  /** The cluster's positions, self included: a send names one of them, never self. */
  std::size_t m_size;
  Stats m_stats;

  /** How many slots a program holds through a `net::Held` right now. Signed: a frame taken and dropped inside its
   * callback releases before `consumed` counts it. */
  std::int64_t m_held{0};

  /** One flag per slot a program may hold, sized by each backend at construction (the arena's receive pool, the UMEM's
   * frames): what a transmit refuses to re-send. */
  std::vector<std::uint8_t> m_held_slots;

  /** The liveness token every taken frame's Held copies: cleared by the destructor, so a Held that outlives its backend
   * releases nothing. */
  std::shared_ptr<std::atomic<bool>> m_alive{std::make_shared<std::atomic<bool>>(true)};

  /** The thread `frame_for` first ran on: the loop's, the one a release is honoured from. */
  std::thread::id m_delivering_thread;
  bool m_delivering_thread_known{false};

  /** A backend knows its own position and the cluster's size from construction: every frame it sends names the first,
   * every `send` is checked against the second. */
  Backend(net::Position self, std::size_t cluster_size) noexcept : m_self(self), m_size(cluster_size) {}

  /**
   * Refuse a send to this node itself or to a position the cluster does not have, before any slot is taken or
   * anything reaches the backend. A `net::Position` can name either.
   * \throws `LogicError` (`unknown-position`) when `peer` is self or past the cluster's size; the message names the
   * position, self and the size.
   */
  void require_peer(net::Position peer) const {
    if (peer == m_self || peer.index() >= m_size) [[unlikely]] {
      throw LogicError(
          ErrorCode::UNKNOWN_POSITION,
          fmt::format("backend: position {} is not a peer of this cluster (self is {}, the cluster has {})", peer,
                      m_self, m_size));
    }
  }

  /**
   * The frame a backend hands the sink: takable, this backend the owner of `slot`. Records the delivering thread on
   * its first call: the loop's, the one `release` is honoured from.
   */
  [[nodiscard]] net::Frame<> frame_for(net::Position sender, net::Packet<mem::ViewBuffer> &packet,
                                       std::size_t slot) noexcept {
    if (!m_delivering_thread_known) [[unlikely]] {
      m_delivering_thread = std::this_thread::get_id();
      m_delivering_thread_known = true;
    }
    return net::Frame<>(sender, packet, *this, slot, &m_alive);
  }

  /**
   * After the sink: whether `frame` was taken (the slot is the holder's, the backend must not re-post it) and the
   * held count stepped when it was. One flag test per frame.
   */
  [[nodiscard]] bool consumed(const net::Frame<> &frame) noexcept {
    if (!frame.taken()) [[likely]] {
      return false;
    }
    ++m_held;
    if (frame.slot() < m_held_slots.size()) {
      m_held_slots[frame.slot()] = 1;
    }
    return true;
  }

  /** Size the held flags: `slots` slots a program may hold (each backend's constructor, from its pool). */
  void size_held_slots(std::size_t slots) { m_held_slots.assign(slots, 0); }

  /** Whether a routine holds `slot` right now: a transmit of its frame throws `LogicError` (`held-frame-sent`). */
  [[nodiscard]] bool is_held(std::size_t slot) const noexcept {
    return slot < m_held_slots.size() && m_held_slots[slot] != 0;
  }

  /**
   * Put `slot` back in its pool and re-post it, the backend's half of a release (UDP: the arena's free list; AF_XDP:
   * the UMEM pool; RDMA: `repost_receive`). Called by `release` on the delivering thread alone.
   */
  virtual void release_slot(std::size_t slot) noexcept = 0;

 public:
  /** The default `CopyFunction`: assigns `source` to `destination` with the assignment operator of `T`. */
  template<typename T>
  static void copy_into(T &destination, const T &source) {
    destination = source;
  }

  ~Backend() override {
    m_alive->store(false, std::memory_order_release);  // every Held still out there releases nothing from now on
    if (m_held > 0) {
      Logger::get().warning(
          "backend: {} slot(s) still held at exit (a net::Held outlives its backend: it must be dropped before the instance)",
          m_held);
    }
    if (m_stats.stragglers != 0 || m_stats.foreign != 0) {
      Logger::get().debug("backend: dropped {} bootstrap straggler(s) and {} foreign datagram(s) on the data port",
                          m_stats.stragglers, m_stats.foreign);
    }
  }

  /**
   * Take back a taken frame's slot (`net::SlotOwner`): on the delivering thread it is re-posted through `release_slot`.
   * From another thread it is not released: counted in `stats().leaked_releases` and logged at exit, since the release
   * is the loop thread's.
   */
  void release(std::size_t slot) noexcept final;

  /** How many slots a program holds through a `net::Held` right now: the count `m_held`, never below zero. */
  [[nodiscard]] std::size_t held_slots() const noexcept { return m_held > 0 ? static_cast<std::size_t>(m_held) : 0; }

  /**
   * Builds a packet for a payload of `payload_bytes` in this backend's own memory, addressed to no peer: what a
   * broadcast or a multicast sends. The packet is the backend's headers and the payload, which is left uninitialised.
   * The headers end with a `net::FrameHeader` whose magic and version are set and whose tag, sender and length are 0.
   * `send<T>` writes the tag; `send`, `broadcast` and `multicast` stamp the sender and the length.
   * \param payload_bytes the payload's size in bytes
   * \return the packet, in a slot or a frame the backend acquired for it
   */
  virtual net::Packet<mem::ViewBuffer> create_packet(std::size_t payload_bytes) = 0;

  /**
   * Builds the same packet for a send to `peer`. AF_XDP checks the position (`require_peer`) and reserves the frame.
   * It forms the Ethernet, IP and UDP headers at the send, from the cluster's record of the peer the packet is then
   * sent to. UDP and RDMA, whose packets carry no transport headers, ignore the position.
   * \param peer the position the packet will be sent to
   * \param payload_bytes the payload's size in bytes
   */
  virtual net::Packet<mem::ViewBuffer> create_packet(net::Position peer, std::size_t payload_bytes) = 0;

  /**
   * Sends a stamped packet to `peer`: the backend's part of `send`. The packet comes from this backend's
   * `create_packet`, or is a received frame sent again. The backend checks that ownership once, at the top of its
   * path, and writes its transport headers if it has any. The call does not wait for the wire: the packet may leave
   * after it returns.
   * \param peer the position the packet goes to; the backend resolves its address from the cluster
   * \param packet the packet to send
   * \return false when the backend refused the frame now: the frame is dropped, its slot freed, the drop counted in
   *         `stats().send_drops`; the model is best-effort and nothing unwinds the loop.
   * \throws `LogicError` (`foreign-buffer`) when `packet` did not come from this backend.
   * \throws `LogicError` (`held-frame-sent`) when a routine holds the frame's slot through a `net::Held`.
   */
  virtual bool transmit(net::Position peer, net::Packet<mem::ViewBuffer> &packet) = 0;

  /** Broadcast a stamped packet, the backend's part of it (\see broadcast). \return false when any destination refused
   * the frame now */
  virtual bool transmit_broadcast(net::Packet<mem::ViewBuffer> &packet) = 0;

  /* The capabilities: an object, or null. */
  /**
   * The multicast capability: one transmission the network fans out (RDMA's hardware group, UDP's joined group or
   * unicast loop). Null when the broadcast is already the one transmission (AF_XDP's L2 broadcast, UDP's limited
   * broadcast). `multicast(packet)` goes through it when present.
   */
  [[nodiscard]] virtual Multicast *multicast() noexcept { return nullptr; }

  /**
   * The passive slots (one-sided writes into a peer's landing area and reads out of it, RDMA), or null.
   * `Commpass::remote_memory()` throws `ConfigError` (`plane-unsupported`) where this returns null.
   */
  [[nodiscard]] virtual RemoteMemory *remote_memory() noexcept { return nullptr; }

  /**
   * The offload (a device that runs a routine's condition and updates off the host: the interface's XDP dispatcher
   * for UDP and AF_XDP), or null (RDMA, by design). The object probes and attaches nothing until a routine is
   * installed through it. The facade's `*_kernel` routines are its one caller. They throw `ConfigError`
   * (`plane-unsupported`) when it is null (\see is_kernel_action_supported).
   */
  [[nodiscard]] virtual Offload *offload() noexcept { return nullptr; }

  /**
   * Stamps the frame header of a packet this backend built or received: the sender is this node, the length the
   * payload's, which is the bytes after the headers. `send`, `broadcast` and `multicast` call it. A received frame
   * sent again (an ack, an echo) is stamped afresh.
   */
  void stamp(net::Packet<mem::ViewBuffer> &packet) const {
    net::frame_header(packet).set_sender(m_self).set_length(
        static_cast<std::uint16_t>(packet.size() - packet.header_bytes()));
  }

  /**
   * Stamp the frame header and hand the packet to the backend (\see transmit).
   * \return false when the backend refused the frame now: dropped, freed, counted in `stats().send_drops` (a
   *         protocol that cares reads the return or the counters; the model is best-effort).
   * \throws `LogicError` (`unknown-position`) when `peer` is self or past the cluster's size, as `require_peer` checks.
   * \throws `LogicError` (`foreign-buffer`) when `packet` did not come from this backend.
   */
  bool send(net::Position peer, net::Packet<mem::ViewBuffer> &packet) {
    require_peer(peer);
    stamp(packet);
    return transmit(peer, packet);
  }

  /** Stamp the frame header and broadcast the packet (\see transmit_broadcast). \return false when any destination
   * refused the frame now */
  bool broadcast(net::Packet<mem::ViewBuffer> &packet) {
    stamp(packet);
    return transmit_broadcast(packet);
  }

  /**
   * Stamp the frame header and multicast the packet: through the multicast object when the backend has one
   * (\see Multicast::transmit), else the broadcast, which is then the one transmission.
   * \return false when the backend refused the frame now
   */
  bool multicast(net::Packet<mem::ViewBuffer> &packet) {
    stamp(packet);
    Multicast *group = multicast();
    return group != nullptr ? group->transmit(packet) : transmit_broadcast(packet);
  }

  /** The conditions met and survived so far. \see Stats */
  [[nodiscard]] const Stats &stats() const noexcept { return m_stats; }

  /**
   * The one-sided plane of this backend, or null when it has none: the register engine's one-sided batches go
   * through it, so no caller names a concrete backend. The blocking word verbs are its too. RDMA implements it.
   * `Commpass::one_sided()` throws `ConfigError` (`plane-unsupported`) where this returns null.
   */
  [[nodiscard]] virtual OneSided *one_sided() noexcept { return nullptr; }

  /* The receive contract: what the loop is built on and what a new backend implements. */

  /**
   * Deliver up to `max` frames to `sink` without blocking. Each frame references the backend's memory (the arena
   * slot, the UMEM frame, the registered region) and is valid until the sink returns. Bootstrap stragglers and
   * foreign datagrams are counted in `stats()` and dropped, never delivered.
   * \return how many events this call delivered: the frames handed to `sink`. On RDMA it adds the one-sided
   *         completions its send-queue drain handed to the plane's completion handler. The loop ends an iteration on
   *         this count, and a one-sided batch has no frame to wait for.
   */
  virtual std::size_t poll(std::size_t max, FrameSink &sink) = 0;

  /**
   * A descriptor that becomes readable when poll() would deliver, for the loop to block on, or -1 when the backend
   * has none and can only spin. A wake that delivers nothing (a foreign datagram, a completion that is no frame) is
   * waited through by the loop, which blocks again until its deadline. A backend keeps such wakes rare, not
   * impossible.
   */
  [[nodiscard]] virtual int readiness_fd() const noexcept = 0;

  /**
   * Called before the loop blocks on readiness_fd().
   * \return true when the caller should poll again instead of blocking. Frames arrived between the last poll() and
   *         the arming: the RDMA backend stashes the completion for its next poll. Or a refused TX wake-up is still
   *         refused after its retry here: on AF_XDP the frames in the ring cannot be answered yet.
   */
  virtual bool arm_readiness() { return false; }

  /** Called after readiness_fd() read ready, before the next poll() (the RDMA backend takes and acknowledges the
   * completion event). */
  virtual void acknowledge_readiness() {}

  /**
   * How the loop waits for this backend's frames when nothing else is due: the most demanding of this and the armed
   * timers' policies wins. AF_XDP returns LOW_POWER (block on the descriptor). UDP returns BALANCED: the loop keeps
   * polling for its grace after an event before it blocks. RDMA returns `SystemConfiguration::power_level`, and
   * HIGH_THROUGHPUT under AUTO: low latency is what the backend is chosen for.
   */
  [[nodiscard]] virtual async::Policy idle_policy() const noexcept { return async::Policy::LOW_POWER; }

  /**
   * Sends `data` to `peer` as a payload of type `T`. It builds a packet of `sizeof(T)`, writes the tag of `T`, copies
   * the object into the body and sends the packet.
   * \tparam T the payload's type
   * \param peer the position of the peer the object goes to
   * \param data the object to send
   * \param copy how the object is copied into the packet; assignment by default
   * \return false when the backend refused the frame now (\see send)
   */
  template<Sendable T>
  bool send(net::Position peer, T &data, const CopyFunction<T> &copy = copy_into<T>) {
    require_peer(peer);  // before the slot is taken
    auto packet = create_packet(peer, sizeof(T));
    net::frame_header(packet).set_tag(meta::tag_of<T>());
    copy(packet.get_body<T>(), data);
    return send(peer, packet);
  }

  /**
   * Multicasts `data` to every peer as a payload of type `T`. The packet is built, tagged and filled as the typed
   * `send` does it, then handed to `multicast`.
   * \tparam T the payload's type
   * \param data the object to deliver to every peer
   * \param copy how the object is copied into the packet; assignment by default
   * \return false when the backend refused the frame now (\see multicast)
   */
  template<Sendable T>
  bool multicast(T &data, const CopyFunction<T> &copy = copy_into<T>) {
    auto packet = create_packet(sizeof(T));
    net::frame_header(packet).set_tag(meta::tag_of<T>());
    copy(packet.get_body<T>(), data);
    return multicast(packet);
  }
};

}  // namespace commpass::backends
