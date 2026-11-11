# The path of a message

!!! info "Source of truth"
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h)
    (the typed `send`, the stamp, the receive contract).
    [`src/backends/{udp,afxdp,rdma}/backend.cpp`](https://github.com/swystems/commpass/tree/main/src/backends)
    (each backend's `transmit` and `poll`; the AF_XDP receive is in `src/backends/afxdp/socket.cpp`).
    [`include/net/header/frame_header.h`](https://github.com/swystems/commpass/blob/main/include/net/header/frame_header.h)
    and [`include/net/frame_filter.h`](https://github.com/swystems/commpass/blob/main/include/net/frame_filter.h)
    (the header and the classification).
    [`include/net/frame.h`](https://github.com/swystems/commpass/blob/main/include/net/frame.h)
    (the frame, the take, the `Held`).
    [`src/runtime/loop.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/loop.cpp)
    and [`include/runtime/actions/routine_table.h`](https://github.com/swystems/commpass/blob/main/include/runtime/actions/routine_table.h)
    (the poll's sink and the dispatch).
    [`include/xdp/programs/`](https://github.com/swystems/commpass/tree/main/include/xdp/programs)
    (the dispatcher and the kernel-side programs).

One message, from the line of protocol code that sends it to the routine that
runs for it on the other node. Each step names the layer and the file that own
it. The three backends differ in two places only: the transmit and the poll.
[The backends, step by step](backends-walkthrough.md) draws those two for each
of them; this page names them.

```text
 sender                                            receiver
 ──────                                            ────────
 protocol: backend().send(peer, value)             routine's update(sender, payload)
   │ facade: Commpass::backend()                     ▲ runtime: RoutineTable::execute
   ▼ backends: Backend::send<T>                      │ runtime: Loop's RoutineSink
     create_packet, the tag, stamp, transmit         │ backends: Backend::poll
   ▼ udp: sendto | afxdp: the TX ring | rdma: a post  │ udp: recvmmsg | afxdp: the queue set's RX rings | rdma: a receive completion
   ▼ the NIC ──────────── the wire ──────────────▶ the NIC
                                                     │ xdp: the dispatcher's slots (UDP and AF_XDP; the kernel-side routines)
                                                     ▼ the kernel's stack (UDP) | the redirect into the socket (AF_XDP) | the queue pair (RDMA)
```

## Out: from `send` to the wire

**The protocol** holds a value of a payload type and a peer's
[position](cluster.md#positions-the-one-per-remote-key). It calls
`backend().send(peer, value)`, as `examples/receive.cpp`, the VR replica
(`examples/protocols/vr_replica.h`) and the failure detector (`examples/fd.cpp`)
do. The register engine builds its packet itself and calls the untyped `send`
described below. `Commpass::backend()` (the facade, `include/commpass.h`) is
the backend the registry built at `init`. Without peers there is none, and the
call throws `ConfigError` (`plane-unsupported`, "Backend not initialized").

**The typed send** (`Backend::send<T>`, `include/backends/backend.h`, layer 7)
checks the position first (`require_peer`), before any slot is taken. It then
asks the backend for a packet of its own memory sized for the payload:
`create_packet(peer, sizeof(T))`. The packet is an arena SEND slot on UDP and
RDMA, and a UMEM frame on AF_XDP. AF_XDP checks the position again and reserves
the frame; the transport headers its frame carries are formed at the send, not
here. The packet's headers end in a fresh `net::FrameHeader`: the magic
and the version set, the tag, the sender and the length zero. The typed send
writes the payload type's tag into the header (`meta::tag_of<T>()`),
copies the value in after the headers, and hands the packet to the untyped
`send(peer, packet)`. That one refuses a position that is this node or outside
the cluster (`require_peer`: `LogicError`, `unknown-position`). It stamps the
header with this node's position and the payload's length (`stamp`), then calls
`transmit` on the backend. Every frame on every backend carries the eight bytes
of `net::FrameHeader`, in network byte order: the magic `0xC5`, the version,
the tag, the sender's position, the length.
`BackendPosition.ASendToSelfOrPastTheClusterIsRefusedBeforeASlotIsTaken` pins
where the check sits; `FrameHeader.LayoutIsPinned` pins the eight bytes.

**The transmit** is the backend's own:

- UDP (`src/backends/udp/backend.cpp`). `transmit` resolves the peer's
  `(ip, port)` from the cluster's record of it (`Cluster::remote`), then goes
  through `send_one` and `send_all` to `send_to`: one `sendto(2)` on the
  data socket. The SEND slot is released as soon as the call returns, since the
  kernel copied the datagram. A refusal the loop survives (`EAGAIN`, `ENOBUFS`,
  an unreachable route, a dead link) is a `false` return and a count in
  `stats().send_drops`. `UdpSendRefused.ARefusedTransmitReturnsFalseAndCounts`
  pins it.
- AF_XDP (`src/backends/afxdp/backend.cpp`). `send_generic` refuses a packet
  outside the UMEM (`foreign-buffer`) and a held frame (`held-frame-sent`). It
  then forms the Ethernet, IP and UDP headers itself from the cluster's record
  of the peer. The source port is this process's, the destination port the
  peer's; the UDP checksum stays zero. `Socket::tx`
  (`src/backends/afxdp/socket.cpp`) puts the UMEM frame on the TX ring and
  wakes the kernel when the ring asks (`kick`). A ring still full after one
  completion pass is a drop, counted in `send_drops`. A refused wake-up is
  retried at the next poll or before the loop blocks
  (`stats().tx_wakeups_refused`).
- RDMA (`src/backends/rdma/backend.cpp`). `transmit` drains the send
  completion queue first when a batch of posts is due (`drain_before_post`).
  The batch is thirty-two posts (`DRAIN_EVERY_POSTS`); the drain comes earlier
  when the send or the receive pool has fewer than thirty-two free slots. It
  then posts one SEND on
  the peer's queue pair (`create_send_request`), under a work request id that
  names the packet's slot. The send's completion frees the slot; a refused
  post is a drop (`send_drops`). The poll has a drain of its own: on every poll
  while a one-sided operation is outstanding, otherwise once in the first poll
  after a post that delivers no frame.
  `RdmaSendDrain.ATransmitDrainsTheSendQueueOncePerBatchOfPostsNotEveryPost`
  and `RdmaSendDrain.ARefusedPostDropsTheFrameAndFreesItsSlot` pin the two.

`broadcast` and `multicast` take the same route through `stamp`. `broadcast`
calls the backend's `transmit_broadcast`. `multicast` goes through the
`Multicast` object when the backend has one, else through `transmit_broadcast`.
On UDP the object is the joined group (`Options::udp_multicast_group`), or the
unicast loop when the peers' ports differ: one datagram per peer. Without
either, `transmit_broadcast` sends one datagram to the limited broadcast
address on this process's port. AF_XDP has no `Multicast` object: its broadcast
is one frame to the L2 broadcast address, or one frame per peer when the ports
differ. RDMA posts once to the hardware multicast group when the cluster has
one, else once per peer (the unicast fan-out). The semantics per backend are in
[Backends → Per-backend `send` semantics](../programming-model/backends.md#per-backend-send-semantics).

## In: from the wire to the routine

**The NIC** hands the frame to the kernel's driver, where the XDP hook runs
first (the kernel-side path below). Then the frame reaches the path the backend
reads:

- UDP. The kernel's IP and UDP stack queues the datagram on the data
  socket. `Backend::poll` is one `recvmmsg(MSG_DONTWAIT)` of up to eight
  datagrams (`RECEIVE_SLOTS`) into the receive slots armed at construction. A
  slot a routine took is replaced in the armed set by a fresh one; when every
  receive slot is held the replacement throws `ConfigError` (`capacity`). `deliver` checks each datagram three times. Its source
  `(ip, port)` must be a peer's endpoint (`Cluster::discovered_position`):
  this node's own looped-back broadcast and any stranger are dropped and
  counted in `stats().foreign`. Its bytes must classify as a frame
  (`net::classify`, `include/net/frame_filter.h`): the magic, a valid header,
  a sender below the cluster's size, a length the bytes cover. A bootstrap
  straggler is counted in `stats().stragglers`; a late discovery hello among
  them is answered with this node's record (`discovery::answer_late_hello`).
  Foreign bytes are counted and dropped. Last, the sender in the header must
  be the endpoint's position. The frame handed on has exactly the length
  its header names. `UdpFrames.EveryReceiveSlotHeldIsRefusedByName`,
  `DataPath.UdpDeliversExactlyTheLength` and the `FrameFilter` tests pin
  these.
- AF_XDP. The dispatcher's redirect sub-program (`xdp::SocketRedirect`,
  `src/xdp/socket_redirect.c`) matches the frames addressed to this process's
  port: Ethernet, IPv4, UDP to the port, the magic and the version. It sends
  them into the AF_XDP socket of the queue they arrived on, through the XSK
  map keyed by the queue index, before the kernel's stack sees them.
  `Backend::poll` serves the queue set's sockets in turn, starting one
  after where the last poll started. Each `Socket::poll`
  (`src/backends/afxdp/socket.cpp`) retries a refused TX wake-up first, then
  peeks one batch of the RX ring: at most `max` descriptors, never more than
  thirty-two (`MAX_BATCH_SIZE`). `deliver_or_drop` classifies each frame as
  the UDP path does, over the bytes behind the transport headers, and checks
  the endpoint against the sender in the header. After the sink returns the
  frame goes back on the fill ring, unless a routine took it or an ack sent
  it. A fresh frame goes on the ring instead then, and a taken frame returns
  when its `Held` dies. The socket wakes the kernel when the fill ring asks
  for it, and tops the ring up to its target after every poll, an empty one
  included.
- RDMA. The frame lands in a posted receive buffer and raises a completion on
  the receive queue. `Backend::poll` first dispatches the completion
  `arm_readiness` may have stashed. It then runs one `ibv_poll_cq` of at most
  `max` completions, never more than thirty-two (`CompletionQueue::POLL_BATCH`).
  `dispatch_receive_completion` handles each. An errored completion is counted
  (`receive_errors`) and its slot re-posted. The bytes are classified after
  the GRH on a group frame, from the first byte on a unicast one. The sender
  of a unicast frame must agree with the queue pair the completion names; a
  group frame from this node itself is dropped. The slot is re-posted after
  the sink returns, or, when a routine took the frame, when its `Held` dies.
  `RdmaSendDrain.AnErroredReceiveCompletionIsCountedAndReposted` pins the
  first of these.

**The sink.** `poll` hands every frame it accepted to a `backends::FrameSink`,
one virtual call per frame. The loop's sink (`Loop::RoutineSink`,
`include/runtime/loop.h`) is the routine table. The frame (`net::Frame<>`,
`include/net/frame.h`) is the sender's position and the packet. It borrows the
backend's memory and is valid until the sink returns, unless the routine takes
it (`frame.take()`). The slot is then the holder's until its `net::Held` dies;
the backend re-posts a slot it still owns and never one it does not. The
release comes back through `net::SlotOwner::release` on the loop thread. A
release from another thread is not honoured: it is counted in
`stats().leaked_releases` ([the network types → Frame](net.md#frame)). A held
frame is read, not re-sent: a `send` of its packet throws `LogicError`
(`held-frame-sent`). A routine that wants the bytes afterwards without holding
the slot copies the payload; the library copies no received frame.
`Frame.ATakenFrameReleasesItsSlotWhenTheHeldDies` and `conformance_frames` in
`tests/support/conformance.h` pin the contract, the latter on every backend.

The poll is step three of the loop's iteration, after the posted tasks and the
due timers and before the wait
([the loop, step by step → The poll](loop-walkthrough.md#the-poll)). The loop
asks for at most `Loop::MAX_POLL` frames per poll, eight. The routines a poll
dispatches are callbacks of the loop: a `step`, or a blocking register `await`,
from one throws `LogicError` (`reentrant-step`;
`Loop.StepInsideARoutineIsRefusedByCode`).

**The dispatch.** `RoutineTable::execute`
(`include/runtime/actions/routine_table.h`, layer 8) reads the frame's tag
and finds the bucket registered for it: the last frame's, cached, or looked up.
A tag nobody registered is counted (`dropped_unknown_tag`) and the frame
dropped. The length is checked once against the bucket's payload size: a
frame shorter than its type is counted (`dropped_short`) and dropped before any
routine runs. When the tag has an `ack` the frame is marked not takable
(`forbid_take`): the ack's re-send owns it, and `take()` throws
`frame-not-takable`. Then the tag's receives, quorums and acks run
in registration order, each with the sender's position and the payload. An
`ack` re-sends the frame it received to its sender through the same
`send(peer, packet)`. The backend stamps it afresh and transmits the received
buffer itself: a receive slot on RDMA, the UMEM frame on AF_XDP. On UDP the
kernel copies the datagram out of the receive slot during `sendto`. A quorum
tallies the sender's position in the round its key names and runs its update
once, on the frame that brings the round's tally to the threshold. The
routines are described in
[Communication primitives and routines](../programming-model/communication.md).
`RoutineTable.AFrameOfATagWithAnAckIsNotTakable` and
`RoutineTable.AShortFrameIsGatedOncePerBucket` pin two of these.

## The kernel-side path

On AF_XDP the interface always carries the dispatcher: the redirect is one of
its sub-programs, installed when the backend is constructed. On UDP the
dispatcher is attached when the first kernel-side routine is installed. The
dispatcher (`xdp::Dispatcher`, `include/xdp/programs/dispatcher.h`, layer 6) is
the process's one XDP program on the interface, embedded and compiled at
build time from `src/xdp/dispatcher.c`. It has sixteen slot functions, each a
no-op until a sub-program replaces it through `freplace`, and one `used` word.
The chain reads the word once per frame and calls the slots that hold a
program alone, in order. The first verdict with the return-now bit decides the
frame; `XDP_PASS` is the verdict when none does.
`DispatcherElf.TheObjectCarriesTheSixteenSlotFunctions` pins the shape.

A kernel-side registration (`receive_kernel`, `ack_kernel`, `quorum_kernel`,
`timeout_kernel`) first claims the payload type's tag in the routine table
(`claim`), so a colliding tag is refused as a user-space one is. The routine is
then described to the instance's `backends::Offload` as a `RoutineSpec`.
The offload is the backend's (`offload()`, lent by UDP and AF_XDP; RDMA returns
null) or the interface's on a single node (`offload_plane`). Without one, or
without XDP on the interface, the registration throws `ConfigError`
(`plane-unsupported`, "Kernel-side routines are not supported on the current
backend or interface"). The XDP implementation (`backends::XdpOffload`, layer
7) generates one sub-program (`xdp::Receive`, `xdp::Quorum`, `xdp::Timeout`),
compiles it through the store, attaches it into a slot, and returns a handle.
`remove` on the handle detaches the program and steps the slot's
generation, so a stale handle is told from the next routine in that slot
(`KernelRoutineRemoval.ARemovedRoutinesSlotIsTakenByTheNext`).

On a frame, the generated program checks that the frame is this process's:
Ethernet, IPv4, UDP to the process's own port, the magic and the version. It
checks the tag, then that the sender position in the header names a member
whose endpoint is the frame's source, then that the payload is in bounds.
It evaluates the condition over the payload and the shared state (the map of
the state), and runs the updates. Then it returns the verdict
(`meta::ReceiveAction`). `DROP` ends the frame in the kernel: user space never
sees it. `RETX` sends it back as `XDP_TX`: the receive and the timeout programs
swap the MAC and IP addresses and the UDP ports, and name this node as the
sender. `PASS` lets the frame continue to the next slot and then to the path
above. There the routine table holds the claim on the type's tag, so the
frame is not counted as unknown. A user-space routine registered on the same
type runs for it
([Kernel-side routines → Receive action](../programming-model/kernel-actions.md#receive-action)).
`XdpQuorumCodegen.TheFilterMatchesThisProcesssPortAndTheEchoSwapsThePorts` and
`ReceiveProgram.GatesOnTheSenderLikeTheQuorumProgram` pin the checks; the
`SubProgramGolden` tests pin the generated source of the three programs.

A `quorum_kernel` keeps one entry per round key in its map, one vote bit per
sender position. It drops every matching frame but the firing one, which runs
the updates and passes. A `timeout_kernel` arms a `bpf_timer` at registration
through a syscall program the kernel runs once; where the kernel has no
syscall programs, the first matching frame arms it. Every matching frame
re-arms the timer and runs the packet updates. The expiry runs the expiry
updates in the timer callback and re-arms, so continued silence fires once per
window ([XDP code generation](xdp-codegen.md)). RDMA has no XDP hook: the
kernel-side routines throw at registration there, as above.

## Where each step lives

| Step | Layer | Where |
|---|---|---|
| the typed send, the stamp, the peer check | 7, backends | `include/backends/backend.h`: `send<T>`, `send`, `stamp`, `require_peer` |
| the frame header | 2, net | `include/net/header/frame_header.h`: `FrameHeader` |
| the frame, the take, the hold | 2, net | `include/net/frame.h`: `Frame`, `Held`, `SlotOwner` |
| the transmit | 7, backends | `src/backends/udp/backend.cpp`: `transmit`, `send_one`, `send_all`, `send_to`; `src/backends/afxdp/backend.cpp`: `send_generic`; `src/backends/afxdp/socket.cpp`: `Socket::tx`; `src/backends/rdma/backend.cpp`: `transmit`, `drain_before_post` |
| the poll and the classification | 7, backends; 2, net | `udp::Backend::poll`, `deliver`; `afxdp::Socket::poll`, `deliver_or_drop`; `rdma::Backend::poll`, `dispatch_receive_completion`; `include/net/frame_filter.h`: `classify` |
| the sink | 8, runtime | `include/runtime/loop.h`: `Loop::RoutineSink`; `src/runtime/loop.cpp`: the poll of `iterate` |
| the dispatch | 8, runtime | `include/runtime/actions/routine_table.h`: `RoutineTable::execute`; `include/runtime/actions/{receive,quorum,ack}.h` |
| the offload seam | 7, backends | `include/backends/offload.h`: `RoutineSpec`, `Offload`, `OffloadHandle`; `include/backends/xdp_offload.h`: `XdpOffload` |
| the kernel-side programs | 6, xdp | `include/xdp/programs/dispatcher.h`; `include/xdp/programs/subprogs/{receive,quorum,timeout,socket_redirect}.h`; `src/xdp/{dispatcher,socket_redirect}.c` |
| the registration | 9, the facade | `include/commpass.h`: `receive`, `quorum`, `ack`, `receive_kernel`, …; `src/commpass.cpp`: `register_kernel_receive`, `register_kernel_quorum`, `register_kernel_timeout` |
