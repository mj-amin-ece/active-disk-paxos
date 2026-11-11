#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

/*
 * The compile-time constants of the library (layer 1, utils), each with the reason for its value: the default port (the
 * facade and discovery) and the bootstrap round's timing (`discovery/round.cpp`). A value's reason lives here and
 * nowhere else.
 */

namespace commpass::constants {
// The default UDP port of a commpass process. The process binds it for the discovery handshake
// (discovery::discover), for the out-of-band exchanges of the backends that follow (discovery::exchange) and,
// under the UDP backend, for the data plane. One port per process: Options::port overrides it, so several
// processes can share a host. The OobHeader's phase byte, not a second well-known port, keeps the bootstrap
// phases from reading each other's datagrams.
inline static constexpr std::uint16_t DEFAULT_PORT = 13254;

// How long the bootstrap round (discovery::run_round, in both configurations) waits for a datagram before it
// re-sends its initial to every peer that has not answered yet.
//
// Neither phase is acknowledged and nothing above them retries, so a datagram lost anywhere strands the whole
// cluster. Every process waits for all of its peers, and one missing answer freezes everyone. Losses happen on
// hardware: a receive queue overflows under the burst of a large cluster's start, or a datagram arrives before its
// peer has bound. On the RDMA path, where both phases share the identity port, a peer still in the other phase drops
// it on the OobHeader check.
//
// The value trades bootstrap latency for burst pressure. It is short enough that a lost datagram costs a fraction
// of a second, not the run. It is long enough that a large cluster under load does not re-send into its own
// congestion. It is a floor, not a schedule: a peer that answers promptly is never re-sent to at all.
inline static constexpr std::chrono::milliseconds BOOTSTRAP_RETRANSMIT{150};

// How many consecutive retransmit ticks may fail entirely (every send to every peer still missing) before the
// bootstrap loops log it at ERROR.
//
// A tick never throws: a transient ENOBUFS in the middle of a start-up burst is a symptom of the burst, and the
// next tick repairs it. A permanent failure (a link that went down mid-bootstrap, a firewall rule that appeared)
// produces the same silence at 6.7 Hz forever. A DEBUG line does not show at the default level. Ten ticks is about
// 1.5 s: far past any congestion episode, far short of a human's patience. The streak resets on the first send that
// succeeds, so a recovered link reports nothing and a relapse is reported again.
inline static constexpr std::size_t BOOTSTRAP_SEND_FAILURE_TICKS = 10;

// How many retransmit ticks a round that has heard every peer keeps going for a peer that has not confirmed,
// before it leaves without the confirmation. A peer confirms by answering this node's hello with `OOB_FLAG_REPLY`,
// the proof that it holds this node's payload.
//
// A round that ends as soon as it has heard everyone knows nothing about whether everyone has heard it. A peer
// whose copy of this node's hello and whose reply were both lost would re-send its hello for ever into the silence
// of a node that had left. A node that left is silent when its process exits right after `init`, and also under
// AF_XDP and RDMA, whose data planes hold no listener on the identity port. The unconfirmed peer is asked again at
// once and at every tick, and a present peer answers within a round trip. So this bound is paid only for a peer that
// is gone or a link that drops everything. It is also paid for a peer that left confirmed while this node's re-sent
// hello was in flight. The ticks count from the one after the last peer was heard, whatever arrives meanwhile. Seven
// ticks is about a second, since ticks are 150 to 300 ms apart. That outlasts an XDP attach or detach on the mlx4_en
// driver, which flaps the link for about 100 ms, with the switch's re-learning on top.
inline static constexpr std::size_t BOOTSTRAP_LINGER_TICKS = 7;

// How long a round that is done keeps its socket open to answer the hellos that arrive right behind the datagram
// that completed it. One lost reply makes a peer re-send its hello back-to-back with the reply that confirms this
// node. A round that left on the spot could not answer it. The peer, not stranded since it holds this node's
// payload, would linger its ticks and warn for nothing. The grace is a few scheduling quanta: the hello is
// microseconds behind the reply on a LAN.
inline static constexpr std::chrono::milliseconds BOOTSTRAP_LEAVE_GRACE{5};
}  // namespace commpass::constants
