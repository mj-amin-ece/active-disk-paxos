# The backends, step by step

!!! info "Source of truth"
    [`src/backends/udp/backend.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/udp/backend.cpp),
    [`src/backends/afxdp/socket.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/afxdp/socket.cpp),
    [`src/backends/afxdp/umem.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/afxdp/umem.cpp),
    [`src/backends/afxdp/backend.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/afxdp/backend.cpp),
    [`src/backends/rdma/backend.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/backend.cpp),
    [`src/backends/rdma/context/base_context.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/context/base_context.cpp),
    [`src/backends/rdma/context/uc_context.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/context/uc_context.cpp),
    [`src/backends/rdma/read_channel.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/read_channel.cpp),
    [`src/backends/rdma/multicast.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/multicast.cpp),
    [`src/backends/rdma/queue_pair/`](https://github.com/swystems/commpass/tree/main/src/backends/rdma/queue_pair);
    the contract they implement is
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h).
    Every function named below is one of theirs. When a step moves, this page moves with it.

This page follows one frame through each backend, out and in: what the
backend does to send it and what it does to receive one. Each step names the
function that owns it. The reference of each backend's knobs, limits and
tables is [Backend implementations](backends.md). The memory the frames live
in is [Memory & buffers](memory.md). The loop that drives every `poll` is
[Concurrency model](concurrency.md).

The three share the frame's shape and the entry points. A frame is a packet
whose last header is the eight-byte [frame header](net.md#frame-header):
magic, version, tag, sender, length. The payload follows. A program sends
through `backends::Backend::send(peer, packet)`, through `send(peer, T &)`,
which builds the packet, or through `broadcast` and `multicast`
(`include/backends/backend.h`). `require_peer` refuses a position that is
this node or outside the cluster (`unknown-position`). `stamp` writes the
sender and the length into the frame header. Then the backend's `transmit`,
`transmit_broadcast` or `Multicast::transmit` takes over. A program receives
through the loop. The loop calls `Backend::poll(max, sink)` with its dispatch
as the sink, eight frames at most per call (`Loop::MAX_POLL`). Between polls
it blocks on `readiness_fd()` as the backend's `idle_policy()` says.

## UDP

The backend is one kernel UDP socket, bound on the data interface to this
process's port, with the arena's slots as its frames
(`include/backends/udp/backend.h`).

### Sending one frame

1. **The packet**. `Backend::create_packet(payload_bytes)` checks the payload
   against the slot less the frame header (`check_payload`: 1492 bytes under
   the default 1500-byte slot, `payload-too-large` above it). It takes the
   first free SEND slot of the arena, acquires it, and zeroes its frame
   header: magic and version set, the rest 0.
2. **The stamp**. `send` writes the sender (this node's position) and the
   payload's length into the frame header and calls `transmit(peer, packet)`.
3. **The address**. `transmit` reads the peer's IP and port off its discovery
   record (`Cluster::remote(peer)`). Two peers can live behind one IP, each
   at its own port.
4. **The datagram**. `send_one` hands one destination to `send_all`.
   `send_all` finds the packet's slot (`find_buffer`). A packet of another
   backend throws `LogicError` (`foreign-buffer`), and a held receive slot
   `LogicError` (`held-frame-sent`). `send_to` issues one
   `sendto(MSG_DONTWAIT)` to `net::socket_address(ip, port)`; a signal (`EINTR`) is
   retried once. A refusal the kernel can give now (`refused_now`: a full send
   buffer, no route, a link down) is `false`, the frame dropped and counted in
   `send_drops`. Any other errno is the socket gone (`EnvironmentError`,
   `socket-io`).
5. **The slot**. `send_all` releases a SEND slot on every way out: sent,
   refused or thrown. A received slot re-sent (an ack, an echo) stays
   acquired. It is one of the armed receive slots, and the kernel copied it in
   `sendto`.

A broadcast (`transmit_broadcast`) is the same path with one datagram to the
limited broadcast address (255.255.255.255, every host on the link) on this
process's own port. It reaches the peers that bound the same port. A multicast
(`Multicast::transmit`) is the same path by the mode decided once at
construction (`decide_multicast_by_port`, over the option and every peer's
record, logged at INFO). With `Options::udp_multicast_group` set, it is one
datagram to the group. The socket joined the group on the interface at
construction (the loop off, a TTL of 1) and leaves it at destruction. Without
a group, it is the limited broadcast. When any peer's port differs from this
process's, both `broadcast` and `multicast` send one datagram per peer at its
own endpoint (`send_loop`), because one datagram cannot reach two ports.

### Receiving one frame

1. **The wait**. The loop blocks on the socket (`readiness_fd`) after the
   `BALANCED` grace. It keeps polling for `Options::balanced_grace` (200 µs by
   default) after an event, then blocks.
2. **The batch**. `poll(max, sink)` resets the address length the kernel
   wrote back into each armed header (`msg_namelen`). It issues one
   `recvmmsg(MSG_DONTWAIT)` of up to `min(max, RECEIVE_SLOTS)` datagrams (eight)
   into the slots armed in the constructor. An empty socket or a signal ends
   the poll with what it has. The socket errors the loop survives (an ICMP
   error queued, a link down, no memory) are counted in `receive_errors` and
   deliver nothing. Any other errno is `EnvironmentError` (`socket-io`).
3. **The checks**. For each datagram, `deliver(slot, from, received, sink)`
   resolves the source `(ip, port)` to a position
   (`Cluster::discovered_position`). A foreign endpoint, this node's own
   looped-back broadcast included, is counted in `foreign` and dropped.
   `net::classify` then reads the bytes. A frame goes on. A bootstrap
   straggler is counted and dropped; one that is a late discovery hello is
   first answered with this node's record (`answer_late_hello`). Anything
   else is counted as foreign. Last, the frame header's sender must be the
   endpoint's position, or the datagram is foreign.
4. **The frame**. The sink gets a packet of exactly the length the header
   names, over the slot's bytes, with the sender the header names
   (`frame_for`). The sink runs the routines for its tag.
5. **The slot**. The slot stays armed for the next poll. A UDP receive
   acquires and releases nothing. The exception is a frame the sink took,
   which the backend's `consumed` flag says. Then a fresh slot from the
   arena's receive pool is armed in its place (`arm(index)`); with every slot
   of the pool held it throws `ConfigError` (`capacity`). The taken slot
   returns to the pool when the holder's `net::Held` dies (`release_slot`).

## AF_XDP

The backend is one AF_XDP socket per queue of its set over one UMEM
(`include/backends/afxdp/backend.h`, `socket.h`, `umem.h`, `queue_set.h`).
The set is queue 0, steered by the port's rule, on a NIC that steers; every
RX queue on one that does not ([the queue set](backends.md#queue-set)). The
redirect program this instance puts in the XDP dispatcher steers this
process's frames into the socket of the queue they arrived on.

### The frames and the four rings

```text
 user space                                         kernel and NIC
 ───────────────────────────────────────────────────────────────────────────
 UMEM: Options::afxdp_umem_frames frames of 4 KB (Umem::DEFAULT_FRAME_SIZE),
       page-aligned, registered with the kernel; a pool of free frame offsets
       (acquire_frame, release_frame); half the frames posted for receive by
       the sockets, each its share on its own fill ring, the other half for sends.

 FILL ring        user ── free frame offsets ──▶ kernel   "receive into these"
                  one per socket (the UMEM's for the first)  (Socket::poll reposts, replenish_fill_ring tops up)
 RX ring          user ◀── descriptors (offset, length) ── kernel   "received"
                  Socket::m_rx                            (Socket::poll peeks a batch)
 TX ring          user ── descriptors ──▶ kernel          "send these"
                  Socket::m_tx                            (Socket::tx, one per frame)
 COMPLETION ring  user ◀── frame offsets ── kernel        "sent: free again"
                  the first socket's (the one that sends)  (Socket::complete_tx reaps into the pool)
```

A producer ring (`RingProd`) is one user space fills; a consumer ring
(`RingCons`) is one the kernel fills (`rings.h`). A descriptor's address
points past the frame's headroom; `Umem::frame_base` masks it back to the
frame when a frame goes to the pool.

### Setup

1. `Umem::Umem(slot_count)` validates the count: a power of two of at least
   twice the default ring size (`invalid-option` otherwise). It allocates the
   region page-aligned (`allocate_buffer`), registers it with the kernel
   together with its fill and completion rings (`xsk_umem__create`), and
   fills the pool with every frame.
2. `Backend::Backend` refuses a slot above the UMEM frame (`invalid-option`)
   or above the MTU (`slot-exceeds-mtu`), then resolves the queue set from
   the request (`resolve_queue_set`). When the NIC steers, it installs the
   ntuple rule that sends the port to the set's one queue (`port_rule`,
   `NetworkInterface::add_ntuple`). When the NIC refuses the rule, the
   constructor throws `ConfigError` (`queues`).
3. `Backend::insert_afxdp_program` puts the redirect program for this
   process's port into the XDP dispatcher of the interface
   (`Dispatcher::emplace_afxdp_program`) and returns the descriptor of the
   XSK map. There is one program per port; an instance re-created on the
   port finds its program in place.
4. `Socket::Socket`, once per queue of the set. The first socket binds the
   UMEM's own fill and completion rings (`Rings::UMEM`, `xsk_socket__create`);
   another creates rings of its own (`Rings::OWN`,
   `xsk_socket__create_shared`). Each has its RX ring sized to half the UMEM
   and the `XDP_USE_NEED_WAKEUP` bind flag. Each registers itself in the XSK
   map under its queue (`xsk_socket__update_xskmap`), sets the broadcast
   option, and posts its share of the receive frames on its fill ring
   (`service_fill_ring`). The share is `afxdp_umem_frames / 2 / sockets`.
5. With several sockets the backend builds an epoll set over their
   descriptors as its readiness. It logs the set and decides the multicast
   mode by the peers' ports as UDP does (`decide_multicast_by_port`, without
   a group). It logs the kernel rule's warning on an mlx5 kernel before 6.17
   (`afxdp_kernel_warning`).

### Sending one frame

1. **The packet**. `Backend::create_packet(peer, payload_bytes)` runs
   `require_peer` first; both forms then check the payload against the
   frame's ceiling (`payload_limit(mtu, frame)`). The ceiling is the MTU, or
   the frame less the Ethernet header when that is smaller, less the IP, UDP
   and frame headers. `Socket::wait_for_free_frame` reaps completions until a
   frame is free (`capacity` after `FRAME_WAIT_SPINS`). Then
   `Umem::acquire_buffer` takes a frame sized for the headers and the
   payload, and the frame header is zeroed.
2. **The stamp**. `send` writes the sender and the length into the frame
   header and calls `transmit(peer, packet)`, which reads the peer's MAC, IP
   and port off its record (`Cluster::remote(peer)`).
3. **The headers**. `send_generic(mac, ip, port, packet)` refuses a frame
   outside the UMEM (`foreign-buffer`) and a frame a routine holds
   (`held-frame-sent`). It forms the three headers in the frame. The Ethernet
   header: this interface's MAC to the peer's, type IPv4. The IP header: this
   node's IP to the peer's, protocol UDP, the total length, the checksum. The
   UDP header: this process's port to the peer's, the length, no checksum
   (none is valid for UDP over IPv4). A broadcast (`transmit_broadcast`)
   forms them to the broadcast MAC and IP, to this process's port, from a
   bare frame. When the peers' ports differ, it is one frame per peer at its
   own port (`send_loop`). Every peer but the last gets a copy of the packet
   in a frame of its own; the last gets the packet itself.
4. **The descriptor**. `Socket::tx(buffer)` reserves one TX descriptor, after
   one `complete_tx` pass when the ring is full. A ring still full is `false`.
   The frame goes back to the pool, unless it is the receive frame of the
   callback in progress, which the receive path reposts. It writes the frame's
   UMEM offset (`Umem::offset_of`) and length into the descriptor, remembers a
   frame the receive callback is sending (`m_rx_frame_sent`), and submits it.
5. **The wake-up**. `tx` ends with `complete_tx`, which runs `kick`: a
   zero-length `sendto(MSG_DONTWAIT)` when the ring asks for a wake-up or the
   last one was refused. A copy-mode kernel takes one batch of the ring per
   call (32 frames, `TX_BATCH_SIZE` in Linux 6.8) and says `EAGAIN` for the
   rest. It publishes its consumer index only once its view of the ring ran
   dry. So `kick` reads the completion ring's producer index around the call.
   When it moved, the rest is pending without a refusal counted, retried at
   `KICK_RETRY_EVERY` (100 µs). A refusal (`KICK_REFUSALS`: `ENOBUFS`,
   `EAGAIN`, `EBUSY`, `ENETDOWN`, with nothing completed during the call) is
   counted once per streak in `tx_wakeups_refused`. It is retried at most
   every `KICK_RETRY_EVERY`, at the next poll and before the loop blocks
   (`Backend::arm_readiness`). A streak of a second is said once at WARNING
   (`KICK_REFUSED_WARN_AFTER`). Any other errno is the socket gone
   (`socket-io`).
6. **The completions**. `complete_tx` then peeks the completion ring and
   returns every sent frame to the pool (`Umem::release_frame`).

### Receiving one frame

1. **The redirect**. The redirect program (`src/xdp/socket_redirect.c`)
   matches an IPv4 UDP frame to this process's port whose first payload bytes
   are the frame header's magic and version. It steers the frame into the
   socket of the queue it arrived on (`bpf_redirect_map` keyed by
   `rx_queue_index`); everything else passes to the kernel. The kernel takes
   a frame off that socket's fill ring, writes the bytes after the headroom,
   and posts a descriptor on its RX ring.
2. **The wait**. The loop blocks at once (`LOW_POWER`) on `readiness_fd`: the
   socket, or the epoll set when there are several. Before it blocks,
   `arm_readiness` services every socket's fill ring and retries a pending
   kick on the sending socket. While the kick stays refused, it asks the loop
   to poll again instead of blocking.
3. **The batch**. `Backend::poll` serves the sockets round-robin, up to `max`
   frames in all, starting one socket later each time. Each
   `Socket::poll(max, sink)` retries a pending kick first. It peeks up to
   `min(max, MAX_BATCH_SIZE)` descriptors (32; the loop asks for 8). The batch
   is bounded before the peek, so every descriptor peeked is processed and
   released. It reserves as many fill-ring slots for the direct repost. A poll
   that received nothing refills a drained fill ring before it returns
   (`service_fill_ring`: one ring-level check when the ring is at its target).
   So a burst the kernel dropped for want of frames, then silence, does not
   leave the socket deaf.
4. **The checks**. For each descriptor, `deliver_or_drop(address, length,
   sink)` parses the Ethernet, IP and UDP headers (`Socket::Headers`) and
   classifies the bytes after them (`net::classify`). A straggler or foreign
   bytes are counted and dropped. For a frame, it takes the sender's
   `(ip, port)` to a position (`Cluster::discovered_position`) and checks the
   frame header's sender against it; a mismatch is foreign. Then it hands the
   sink a packet of exactly the length the header names over the frame
   (`frame_for`, the slot being the frame's index).
5. **The frame's slot**. The frame goes back on the fill ring in its reserved
   slot. A fresh frame from the pool (`replacement_frame`) takes its place
   when the sink sent it or took it. A sent frame is the TX ring's until its
   completion returns it (`m_rx_frame_sent`). A taken one is the holder's
   (`m_rx_frame_taken`, the backend's `consumed` flag read after the sink). It
   returns to the pool when the `net::Held` dies (`release_slot`). When the
   fill ring was full, the frame goes back to the pool, unless it was sent or
   taken.
6. **The top-up**. The batch's fill slots are submitted and the RX batch
   released. `replenish_fill_ring` tops this socket's fill ring up to its
   share of the receive half from the pool, never below an eighth of the
   frames, which stay for sends. After every submit on the fill ring the
   socket asks whether the kernel wants a wake-up
   (`xsk_ring_prod__needs_wakeup`). When it does, `rx_wakeup` sends a
   zero-length `recvfrom`, at most once per `KICK_RETRY_EVERY`, counted in
   `Stats::rx_wakeups`.

## RDMA

The backend is a UC context (the two-sided data path), a read channel (the
one-sided plane) and, when the cluster decides so, a multicast channel
(`include/backends/rdma/backend.h`). They share one device, one protection
domain and the arena's three regions.

### The queue pairs and the queues

```text
 this node                                                        peer p
 ────────────────────────────────────────────────────────────────────────────
 UCContext        UCQueuePair[p] ──── UC SEND (one post) ────▶  p's pair to this node
   (data path)    shared receive queue ◀── every peer's sends   the RECEIVE slots are posted here
                  one pair per peer, this node's own slot empty

 ReadChannel      RCQueuePair[p] ── READ / CAS / WRITE ───────▶  p's landing area, p's atomic plane
   (one-sided)    loopback pair (RC, connected to itself) ────▶  this node's own atomic words
                  one pair per peer, plus the loopback one when the device serves atomics

 MulticastChannel UDQueuePair ── one post to the group's address handle ──▶ every attached pair
   (the group)    the fabric replicates; the top half of the RECEIVE slots is its

 BaseContext      receive_cq (its completion channel is readiness_fd), send_cq (one drain routes every completion)
                  regions: RECEIVE + SEND (local access), LANDING (remote read and write), the atomic word plane
```

The pairs and the queues are owning classes (`completion_queue.h`,
`queue_pair/*.h`): created by value, destroyed by a deleter that logs a
refusal, never copied. A default-constructed one is empty, which is what the
per-peer tables hold at this node's own position.

### Setup

1. `BaseContext::BaseContext` opens the device the interface names
   (`open_device`) and allocates the protection domain. It registers the
   receive and send areas as one region with local access, and the landing
   area with remote read and write. The atomic word plane is registered with
   remote atomics (`IBV_ACCESS_REMOTE_ATOMIC`), or without the flag when the
   provider refuses it. It creates the receive queue's event channel and the two completion
   queues (`CompletionQueue::create`); the receive queue takes the configured
   completion vector, or vector 0. Whether atomics work is the device probe's
   word (`atomic_capable`), not the registration's.
2. `UCContext::UCContext` creates the shared receive queue and one UC pair
   per peer in INIT (`UCQueuePair::create_with_srq`, `init`). It runs the UC
   handshake round over `discovery::exchange`: 16 bytes per peer, the pair's
   number, this node's landing key and landing address
   (`UC_HANDSHAKE_BYTES`). Each reply connects its pair
   (`UCQueuePair::connect`: RTR with the peer's address and the path MTU,
   then RTS) and records the peer's landing key and address. The receive
   area is posted on the shared queue (`create_receive_request`) but for the
   top half, the multicast channel's slots.
3. `Backend::Backend` checks every peer's record against the geometry of this
   node's arena (`agreed_geometry`, `peer-record`), then decides the
   multicast group cluster-wide (`decide_multicast` over the port flag of
   every record). The channel is built when every node's port is an active
   Ethernet port, `Options::rdma_multicast` is `AUTO` and the cluster has a
   peer. `MulticastChannel::MulticastChannel` takes a UD pair to RTS,
   computes the group from the peer list (`group_gid`) and joins it
   (`ibv_attach_mcast`). It builds the group's address handle with a RoCE v2
   source GID (`multicast_sgid_index`). It holds an MLD membership for the group
   on the interface, so a snooping switch learns a listener. The top half of
   the receive pool (`receive_slots_of(geometry)`) is posted on it. A channel
   the device refuses leaves the unicast fan-out, logged at WARNING; the
   decision is logged at INFO otherwise.
4. `ReadChannel::ReadChannel` runs in five named steps.
   `peer_retry_policy_for` picks the peer pairs' retry policy by the device:
   fail-fast on hardware, the software policy on a software RDMA device
   (`RCQueuePair::retry_policy_for`). `create_peer_pairs` creates one RC pair
   per peer in INIT (`RCQueuePair::create`, `init` with remote atomics when
   the device serves them). `create_loopback_pair`, when the device serves
   atomics, connects a pair to itself with the patient retry policy
   (`connect_raw`, `RCQueuePair::PATIENT`). `advertised_words` is this
   node's plane: `REGISTER_WORDS`, or zero when the device cannot serve
   atomics or the node is a client (`Role::CLIENT`). `exchange_handshakes`
   runs the read handshake round: 20 bytes per peer, the pair's number, this
   node's atomic key, address and word count (`READ_HANDSHAKE_BYTES`). Each
   reply connects the peer's pair with the retry policy and records its
   plane.
5. `Backend::probe_atomic_byte_order` runs when the device serves atomics.
   One CAS through the loopback pair against the plane's last word
   (`PROBE_WORD`) reads the operand order off the answer
   (`atomic_byte_order`). The value itself means host order, its byte swap
   the wire's. A swapped order is confirmed with a second CAS and a READ; neither
   order, or a failed confirmation, is `atomic-byte-order`.

### Sending one frame

1. **The packet**. `Backend::create_packet(payload_bytes)` checks the payload
   against the slot less the frame header (`payload-too-large`), takes the
   first free SEND slot, acquires it, and zeroes its frame header.
2. **The stamp**. `send` writes the sender and the length and calls
   `transmit(peer, packet)`.
3. **The drain at the head**. `drain_before_post` runs the one drain of the
   send queue (`drain_send_cq`) once per `DRAIN_EVERY_POSTS` posts (32). It
   also runs at once when fewer than 32 SEND slots or fewer than 32 RECEIVE
   slots are free. The receive pool matters because a received frame retained
   or re-sent holds its slot until its RETX completion is reaped. The post is
   counted after the drain, so the
   first idle poll after it drains too (step 6 of the receive). A passive
   write (`RemoteMemory::write`) goes through the same head drain.
4. **The post**. `transmit` finds the packet's slot (`find_buffer`:
   `foreign-buffer` for another arena's packet). A frame a routine holds is
   refused (`held-frame-sent`). A received frame re-sent is acquired for its
   post. The work request id is the kind and the slot: SEND, or RETX for a
   re-sent receive slot (`WorkRequestID`).
   `BaseContext::create_send_request(peer, wire, id)` posts through
   `UCContext::post_send` to `UCQueuePair::post_send`: one `ibv_post_send` on
   the peer's pair. The wire is the bytes from the frame header on
   (`wire_of`); a group frame's GRH stays behind. That is why the slot is the
   packet's, not derived from the wire. A refusal (the queue full, the pair
   gone) is `false`. `drop_unposted` counts it in `send_drops`, frees a SEND
   slot or returns a RECEIVE slot to its queue.
5. **The completion**. The slot is released when its completion comes through
   the drain. `drain_send_cq` routes a SEND or RETX completion to
   `complete_send_wc`. An error status is counted in `send_errors` and the
   pair's peer marked unreachable (`mark_unreachable`, once per peer, at
   WARNING). `complete_send` then releases the slot on its last completion
   (`SendFanout`: a broadcast owes one per peer); a RETX slot goes back to its
   queue pair through `repost_receive`.

A broadcast (`transmit_broadcast`) is one post per peer on one slot. The
fan-out is armed with the peer count before the first post and lowered
afterwards by the posts the device refused; a slot no post took goes back at
once. A multicast (`Multicast::transmit`) is one post to the group's address
handle (`MulticastChannel::post_send`) when the cluster has a group, else the
broadcast. The group frame is bounded by the port's active MTU less the
40-byte GRH (`ud_payload_limit`; `payload-too-large` above it).

### Receiving one frame

1. **The wait**. The loop spins through `poll` under `HIGH_THROUGHPUT`, the
   RDMA backend's wait when `SystemConfiguration::power_level` is `AUTO`.
   Under `BALANCED` or `LOW_POWER` it blocks on the receive queue's completion
   channel (`readiness_fd`), after the grace under `BALANCED`. Before it
   blocks, `arm_readiness` calls `ibv_req_notify_cq`, then polls once. A
   completion that landed before the arming is stashed for the next `poll` and
   the loop polls again instead of blocking. `acknowledge_readiness` takes the
   event and acknowledges it (`ibv_get_cq_event`, `ibv_ack_cq_events`).
2. **The batch**. `Backend::poll(max, sink)` dispatches the stashed
   completion, then one `ibv_poll_cq` of up to `min(max, 32)` completions on
   the receive queue.
3. **The checks**. For each completion, `dispatch_receive_completion` clears
   the slot's pending bit. An error status reposts the slot and counts
   `receive_errors`. `net::classify` reads the bytes after the 40-byte GRH
   the fabric prepends on a group frame, at the start on a UC one. A
   straggler or foreign bytes are counted and the slot reposted. On a UC pair
   the sender is the pair's peer (`UCContext::received`: the completion's
   queue pair number to a position), which must agree with the frame header.
   On the group the sender is the header's; a frame naming this node is the
   group's loopback, dropped.
4. **The frame**. The sink gets a packet of exactly the length the header
   names over the slot (`frame_for`); a group frame's packet starts at the
   GRH.
5. **The slot**. The slot goes back to its queue pair (`repost_receive`: the
   shared receive queue, or the group's pair for the top slots,
   `receive_queue_of`). Two cases keep it off the queue. When a send inside the
   sink re-sent it, the slot is acquired and its RETX completion reposts it.
   When a routine took the frame (`consumed`), the slot stays off the queue
   until the holder's `net::Held` dies, when `release_slot` re-posts it. The
   contexts hand the backend the sender and the packet
   (`BaseContext::received`); the backend builds the frame it owns through
   `frame_for`.
6. **The send queue**. While a one-sided operation is outstanding, `poll` runs
   the drain on every call. Its live one-sided completions reach the plane's
   handler and count as events of the poll. Otherwise the first poll after a
   post that delivers no frame runs it once. What the send queue holds then is
   reaped: the previous post's completion as a rule, this post's when the
   device was quick. So on a latency-bound path the count never reaches the
   batch and the head drain of step 3 does not run. The batch is the
   throughput path's (every poll delivering frames) and the blocking loop's. A
   blocking loop blocks first after an iteration that delivered, so no idle
   poll follows a post made in a handler.

### The one-sided plane, in one pass

A posted operation (`post_read_atomic`, `post_cas_atomic`,
`post_write_atomic`, and the `_self` forms over the loopback pair) checks the
target and the word first (`target_index`, `check_atomic`). It then goes
through `post_one_sided`. A ticket comes from the target's landing ring
(`LandingRing::acquire`: the landing slot and its generation). The work
request id carries the kind, the slot and the generation. The post goes on
the read channel's pair: `ReadChannel::post_read_word`, `post_cas_word` or
`post_write_word`, over `RCQueuePair::post_read`, `post_cas` or `post_write`.
A post that throws releases its slot first. A CAS operand goes through
`to_device` under the probed byte order; a WRITE stages its value in the
operation's own landing word.

Its completion comes through the drain. `complete_one_sided_wc` reaps it
(`reap_one_sided_wc`: the ring says whether the slot still holds this
operation; a CAS result is normalised to host order in its landing word). A
failed operation marks its peer unreachable. A straggler, whose generation
the ring no longer holds, is freed unreported. The completion of the slot a
blocking verb awaits ends that verb. Any other live completion runs the
installed handler before the slot is freed, and counts as an event of the
poll.

A blocking verb (`OneSided::read_word`, `OneSided::cas_word`,
`OneSided::write_word`) is a post plus `await_slot`, which drains until its
own slot completes. A blocking verb from inside the handler is refused
(`nested-wait`). A passive write (`RemoteMemory::write`) is one RDMA WRITE of
the packet's body into the peer's landing slot over the UC pair
(`UCContext::post_write`). The drain releases its SEND slot like any send
slot. A passive read (`RemoteMemory::read`) is one RDMA READ over the RC pair
into a local landing slot (`ReadChannel::post_read`), awaited through the
drain (`complete_passive_read_wc`).

## Where each step is pinned

- UDP: `tests/privileged/backends/udp_send_refused_test.cpp` (the refused
  transmit, the foreign packet),
  `tests/unit/backends/backend_conformance_udp_test.cpp`
  (`UdpFrames.EveryReceiveSlotHeldIsRefusedByName`: the re-arm's refusal),
  and the `DataPath` harness over `lo`
  (`tests/privileged/backends/data_path_test.cpp`).
- AF_XDP: `tests/unit/backends/afxdp_queue_set_test.cpp` (the queue set's
  resolution) and `tests/unit/backends/umem_frame_test.cpp` (the frame
  base). The `DataPath` harness over a veth pair (the kick's retry, the
  re-sent frame's ownership).
  `tests/privileged/backends/afxdp_multi_queue_test.cpp` (one socket per
  queue of a four-queue veth).
  `tests/privileged/backends/afxdp_wakeup_test.cpp` (`AfxdpWakeup.*`: the
  fill ring's and the TX ring's wake-ups).
  `BackendConformance.AfxdpAHeldFrameLeavesTheFillRingAndReturnsToThePool`
  (the taken frame). The matrix cell `pingpong verify, window 64 [afxdp]`.
- RDMA: `tests/privileged/backends/rdma_send_drain_test.cpp` (the owners of
  the drain, the failed completions, the group's pending bit; the idle
  poll's drain in
  `RdmaSendDrain.AnIdlePollDrainsTheSendQueueOnceAfterAPostAndAOneSidedPostKeepsDraining`
  and `RdmaSendDrain.APollThatDeliversAFrameSkipsTheDrain`).
  `tests/unit/backends/atomic_order_test.cpp` (the probe's reading of the
  answer). `tests/privileged/backends/rdma_large_slot_test.cpp` (the
  geometry). `tests/unit/backends/rdma_receive_queue_test.cpp` (the slot's
  queue pair). `tests/unit/backends/rdma_verbs_objects_test.cpp` and
  `tests/privileged/backends/rdma_verbs_objects_test.cpp` (the owning
  wrappers). `tests/unit/backends/landing_ring_test.cpp` (the ring and the
  work request id). `tests/unit/backends/multicast_group_test.cpp` (the
  group's bytes). `tests/privileged/backends/backend_conformance_test.cpp`
  (the conformance suite).
- Every backend's taken frame:
  `tests/unit/backends/backend_capabilities_test.cpp` (`SlotOwner.*`,
  `Held.*`: the release's thread rule).
