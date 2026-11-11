#pragma once
#include "backends/backend.h"
#include "mem/arena_geometry.h"
#include "net/address/ip_address.h"
#include "system/configuration.h"
#include "system/cpu/isolation.h"
#include "system/role.h"
#include "utils/constants.h"
#include "utils/logger.h"

#include <chrono>
#include <cstdint>
#include <optional>

/*
 * The instance's options (layer 9, the facade): every knob `Commpass::init` takes, with its default and the page
 * that explains it (`docs/internal/programming-model/system-configuration.md`, `api.md`'s Options block). The
 * backends read their share through `backends::BackendContext`. The loop and the cluster read theirs at init, the
 * placement in the prologue of `run()`.
 */

namespace commpass::detail {

/** The loop's BALANCED grace by default: `runtime::Loop::DEFAULT_GRACE` (asserted equal in `commpass.cpp`). */
inline constexpr std::chrono::microseconds DEFAULT_BALANCED_GRACE{200};

/**
 * The instance's options: what `Commpass::init` takes besides the interface and the peer list. Every field has a
 * default; a program sets the ones it needs.
 */
struct CommpassOptions {
  /** The backend to use, or nullopt to let the registry pick the first one every node supports (RDMA, AF_XDP, UDP). */
  std::optional<backends::Kind> backend{std::nullopt};

  /** The process-wide log level, applied before `init` builds anything; WARNING by default. */
  LogLevel log_level{Logger::DEFAULT_LEVEL};

  /**
   * The system configuration: the isolation level, the kernel-isolated cores' policy, the power level, the cores
   * and the queues. Read at init, where `queues` is fixed, and in force unless `Commpass::config_options()` replaces
   * the rest before `run()`. \see system::SystemConfiguration
   */
  system::SystemConfiguration system{};

  /**
   * This node's membership role. A full MEMBER (the default) hosts a replica slot per register, serves, is counted in
   * quorums and may issue operations. A CLIENT issues operations, hosts nothing, never serves and is never counted in
   * quorums. Recorded on the local System at init and carried by the discovery record. \see system::Role
   */
  system::Role role{system::Role::MEMBER};

  /**
   * The UDP port this node's process listens on. Defaults to constants::DEFAULT_PORT, which is what a
   * one-process-per-host deployment uses. Recorded on the local System at init and carried by the discovery record,
   * so several processes on the same host are individually addressable. \see constants::DEFAULT_PORT
   */
  std::uint16_t port{constants::DEFAULT_PORT};

  /**
   * Size in bytes requested for the UDP data socket's kernel receive and send buffers. A large receive buffer lets
   * the kernel queue a burst of inbound datagrams while the single-threaded run loop is busy, instead of dropping
   * them. A drop costs the application-level retransmission timeout. The send buffer is its egress counterpart for
   * fan-out bursts. The request prefers the privileged SO_RCVBUFFORCE / SO_SNDBUFFORCE, which bypass
   * net.core.rmem_max / wmem_max and need CAP_NET_ADMIN, which a run as root has. Unprivileged, it falls back to the
   * sysctl-capped variants. The effective sizes are logged at DEBUG, and a request the kernel clamped is logged as a
   * WARNING naming the sysctl to raise. `0` leaves the kernel defaults untouched. Only the UDP backend consumes
   * this; AF_XDP sizes its own rings and RDMA its receive pool.
   */
  int udp_socket_buffer{16 * 1024 * 1024};

  /**
   * Number of frames in the AF_XDP UMEM, the receive-provisioning sibling of `udp_socket_buffer`. Half the frames are
   * kept posted on the fill ring for the NIC to receive into; the other half back transmissions. The posted half is
   * the burst the socket can absorb while the application's single thread is away from the receive loop. A NIC that
   * finds the fill ring empty drops arrivals in hardware (its `rx_out_of_buffer` counter). Must be a power of two and
   * at least 4096, twice the default ring. Each frame is one page (4 KB), so the default costs 16 MB of pinned
   * memory. Raise it for deep closed-loop fan-in on one node; the working set grows with it, so re-validate peak
   * throughput after large increases.
   */
  int afxdp_umem_frames{4096};

  /**
   * The arena's geometry: the slot size and the receive, send and landing pools every backend reads. The defaults
   * are the constants, so a program that sets nothing reads nothing new. UDP and AF_XDP throw `ConfigError`
   * (`slot-exceeds-mtu`) for a slot above the interface's MTU. RDMA's unicast takes any slot, since the HCA segments
   * at the path MTU (a 4096-byte slot carries 4000-byte payloads); its group multicast keeps the active MTU's bound.
   * The RDMA record carries the four numbers, since a peer's landing address is `base + slot * stride` on every node.
   * A peer whose geometry differs is refused at the bootstrap (`peer-record`).
   */
  mem::ArenaGeometry arena{};

  /**
   * Whether the RDMA backend attaches a hardware multicast group on the cluster interface's port (AUTO) or always
   * takes the unicast loop (OFF). \see backends::RdmaMulticast
   */
  backends::RdmaMulticast rdma_multicast{backends::RdmaMulticast::AUTO};

  /**
   * The IP multicast group the UDP backend joins on the cluster interface and `multicast` sends to. Unset,
   * `multicast` is one datagram to the limited broadcast address. When any peer's port differs from this process's,
   * `multicast` and `broadcast` take the unicast loop over the peers whatever this says: one datagram cannot reach
   * two ports. The mode is decided once at construction and logged at INFO. The group must be in 224.0.0.0/4
   * (239.255.0.0/16 for a site): `init` throws `ConfigError` (`udp-multicast-group`) otherwise. The examples read it
   * from COMMPASS_UDP_MULTICAST_GROUP.
   */
  std::optional<net::IpAddress> udp_multicast_group{std::nullopt};

  /**
   * How long a Policy::BALANCED backend's loop keeps polling after an event before it blocks. The default is the
   * order of a round trip through the kernel's UDP stack, so a request-reply exchange is served by polls and an idle
   * node blocks within it. Zero blocks at once.
   */
  std::chrono::nanoseconds balanced_grace{DEFAULT_BALANCED_GRACE};

  /**
   * How long a bootstrap loop may wait for the peers that have not answered before it gives up.
   *
   * `std::nullopt` (the default) makes both loops wait forever. That is right for a cluster whose nodes merely start
   * at different times: every process waits for all of its peers, and a slow starter is not a failure. It is wrong
   * for an automated run, where a mistyped peer list or a firewall rule otherwise burns the job's whole wall clock in
   * silence.
   *
   * The budget is per round, not a cumulative bootstrap budget. Discovery (`discovery::discover`) gets the full
   * value, and so does every `discovery::exchange` round that follows it, each measured from the moment that round
   * began. Each round is an independent wait for a different set of answers, so this is the simplest semantics that
   * is still sound.
   *
   * On expiry the round throws `EnvironmentError` (`peer-unreachable`), naming the peers that never answered. The
   * deadline is only checked when the receive wakes up, so expiry can be up to one `constants::BOOTSTRAP_RETRANSMIT`
   * (150 ms) late. Pick a value comfortably above the cluster's real start-up spread.
   *
   * \see system::bootstrap_deadline
   */
  std::optional<std::chrono::milliseconds> bootstrap_timeout{std::nullopt};
};
}  // namespace commpass::detail
