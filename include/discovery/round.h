#pragma once

#include "mem/buffer.h"
#include "net/oob_header.h"
#include "system/peer_list.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>

/*
 * The bootstrap round (layer 4, discovery): the one retransmitting request-and-reply loop both bootstrap phases are.
 * Discovery (`discovery::discover`) runs it to collect the members' records; the RDMA contexts run it
 * (`discovery::exchange`) to trade queue-pair numbers and keys once per peer. The late-hello answer the UDP data socket
 * gives after the rounds lives here too.
 */

namespace commpass::discovery {

/** One peer of a round: where to send, what to send it, how many payload bytes to expect back. */
struct RoundPeer {
  std::string name;
  system::Endpoint endpoint;
  mem::ViewBuffer outgoing;
  std::size_t expected;
};

/** The parameters the two bootstrap rounds differ by. */
struct Round {
  net::OobPhase phase;
  std::string_view label;                            ///< "Discovery" or "Exchange": the word the log lines start with
  unsigned ifindex;                                  ///< the interface the socket binds to (SO_BINDTODEVICE)
  std::uint16_t local_port;                          ///< this process's identity port: what the peers address it on
  std::optional<std::chrono::milliseconds> timeout;  ///< per round; nullopt waits forever (Options::bootstrap_timeout)

  /**
   * The local discovery record, with which an EXCHANGE round answers a late DISCOVERY hello from a round peer. The
   * hello is an `OOB_FLAG_INITIAL` of a record's size; the answer is an `OOB_FLAG_REPLY`. That is the straggler
   * case: a peer still in discovery can no longer reach the loop we left. Without the answer it re-sends forever
   * while everyone here waits on it.
   */
  std::optional<mem::ViewBuffer> late_hello_reply;
};

/**
 * Called once per peer with its payload: a view into the round's receive buffer, valid for the call. The view is
 * passed by value because a view is a span, and the record parsers want a mutable one. Returning false leaves the
 * peer pending, and its next datagram is offered again (a record whose port does not match its source, a record
 * that fails to deserialize).
 */
using Accept = std::function<bool(std::size_t peer, mem::ViewBuffer payload)>;

/**
 * Runs one round. It binds the identity port and sends every peer its outgoing payload as an initial
 * (`OOB_FLAG_INITIAL`). It answers each initial with the peer's outgoing payload as a reply (`OOB_FLAG_REPLY`), and
 * re-sends the initial to the peers still pending every `constants::BOOTSTRAP_RETRANSMIT`. The round ends when
 * every peer's payload is accepted and every peer has replied, or the linger has passed without the last replies.
 * It drops every datagram that is short, foreign, from another phase, with a flag above `OOB_FLAG_REPLY`, from an
 * unknown (ip, port) or not of the peer's `expected` size. The size is the real one (MSG_TRUNC): a longer datagram
 * is dropped, not truncated and accepted. A peer's payload is offered to `accept` until `accept` returns true for
 * it.
 *
 * \throws `EnvironmentError` (`socket-setup`) when the socket cannot be bound to the device or the port (the port
 * is busy: a UDP backend holds it).
 * \throws `EnvironmentError` (`socket-io`) when an initial or a reply cannot be sent (a retransmit tick never
 * throws), or a receive fails.
 * \throws `EnvironmentError` (`peer-unreachable`) when `round.timeout` is set and ran out; the message names the
 * peers still missing.
 */
void run_round(const Round &round, std::span<const RoundPeer> peers, const Accept &accept);

/**
 * Whether `datagram` is a late DISCOVERY hello: an `OOB_FLAG_INITIAL` datagram of our version and a record's size,
 * from a peer still in discovery. A process that left discovery can no longer be reached by the loop it exited. So
 * every later holder of the identity port (an exchange round, the UDP data socket) answers one with the local
 * record, as an `OOB_FLAG_REPLY`. Otherwise the straggler re-sends forever into silence while everyone waits on it,
 * and the bootstrap never completes. One lost reply at the end of discovery can cause it.
 */
[[nodiscard]] bool is_late_hello(std::span<const std::uint8_t> datagram) noexcept;

/**
 * Answers a late hello from `source` with `record` (the local discovery record, `Cluster::local_record`) as a
 * DISCOVERY reply (`OOB_FLAG_REPLY`) on `fd`. Best effort, like a retransmit tick: the straggler asks again if the
 * answer is lost. The caller has checked that `source` is a known peer: a process must not become a record
 * reflector for foreign traffic.
 * \return false when the send failed (errno set), for the caller's debug line
 */
bool answer_late_hello(int fd, const sockaddr_in &source, std::span<const std::uint8_t> record) noexcept;

}  // namespace commpass::discovery
