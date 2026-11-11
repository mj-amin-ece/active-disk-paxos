# Backend implementations

!!! info "Source of truth"
    - [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h): the contract, `Kind`, `BackendOptions`, `Stats`.
    - [`include/backends/registry.h`](https://github.com/swystems/commpass/blob/main/include/backends/registry.h) and [`src/backends/registry.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/registry.cpp): the registry and the shipped table.
    - [`multicast.h`](https://github.com/swystems/commpass/blob/main/include/backends/multicast.h), [`remote_memory.h`](https://github.com/swystems/commpass/blob/main/include/backends/remote_memory.h), [`one_sided.h`](https://github.com/swystems/commpass/blob/main/include/backends/one_sided.h), [`offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/offload.h): the four capabilities.
    - [`include/backends/udp/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/udp/backend.h) and [`src/backends/udp/backend.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/udp/backend.cpp): UDP.
    - [`include/backends/afxdp/`](https://github.com/swystems/commpass/tree/main/include/backends/afxdp) and [`src/backends/afxdp/`](https://github.com/swystems/commpass/tree/main/src/backends/afxdp): AF_XDP.
    - [`include/backends/rdma/`](https://github.com/swystems/commpass/tree/main/include/backends/rdma) and [`src/backends/rdma/`](https://github.com/swystems/commpass/tree/main/src/backends/rdma): RDMA.

This page is the implementation companion to the user-facing
[Backends](../programming-model/backends.md). Read that page first for the
selection algorithm and the public API. This one says what each backend does
behind the `Backend` virtual table: its knobs, its limits and its tables.
[The backends, step by step](backends-walkthrough.md) follows one frame
through each of them.

## Common shape

All three backends derive from `commpass::backends::Backend`. The contract
every backend implements:

- `create_packet(payload_bytes)` and `create_packet(peer, payload_bytes)`: a packet in the backend's own memory.
- `transmit(peer, packet)` and `transmit_broadcast(packet)`: the sends, each returning `false` for a frame refused now.
- The receive contract: `poll`, `readiness_fd`, `arm_readiness`, `acknowledge_readiness`, `idle_policy` (below).
- `release_slot(slot)`: a taken frame's slot back to the backend's pool (the re-post by ownership, below).
- Four capability accessors returning an object or null: `multicast()` (`backends::Multicast`), `remote_memory()` (`backends::RemoteMemory`), `one_sided()` (`backends::OneSided`), `offload()` (`backends::Offload`).

A backend implements the interfaces it has. RDMA has the multicast (when
the cluster has a group), the remote memory and the one-sided plane. UDP
has the multicast (its joined group or its unicast loop). UDP and AF_XDP
lend the offload: an `XdpOffload` over the interface's dispatcher, built on
the first `offload()` call. RDMA has no offload, and a kernel-side routine
registered on it throws `ConfigError` (`plane-unsupported`).

The base owns the frame header's stamp: `send`, `broadcast` and
`multicast` write the sender and the length, then call the backend's
transmit. It owns the peer check too (`require_peer`: `LogicError`,
`unknown-position`, for self or a position past the cluster). Each backend's
constructor takes what it needs of the `BackendContext` the registry hands
its factory:

```cpp
udp::Backend(system::Cluster &cluster, system::NetworkInterface &interface, int socket_buffer_bytes,
             std::optional<net::IpAddress> multicast_group, std::optional<unsigned> queue = std::nullopt,
             std::function<xdp::Dispatcher &()> dispatcher = {}, const mem::ArenaGeometry &arena = {});
afxdp::Backend(system::Cluster &cluster, system::NetworkInterface &interface,
               const std::function<xdp::Dispatcher &()> &dispatcher, int umem_frames,
               std::span<const unsigned> queues = {}, const mem::ArenaGeometry &arena = {});
rdma::Backend(const system::Cluster &cluster, system::NetworkInterface &interface,
              RdmaMulticast multicast = RdmaMulticast::AUTO, async::Policy wait = async::Policy::HIGH_THROUGHPUT,
              std::optional<unsigned> queue = std::nullopt, const mem::ArenaGeometry &arena = {});
```

Each backend's `static Entry registry_entry()` is its contract with the
library. The registry (`backends/registry.h`) holds one `Entry` per backend,
and the facade selects and constructs through it (see
[Backends → The backend kind and the registry](../programming-model/backends.md#the-backend-kind-and-the-registry)).
An entry carries the kind, its name, the `one_process_per_host` flag, the
`supported` probe, the `addressable` rule, the `make` factory and the two
record hooks (`capabilities`, `parse_capabilities`). The shipped table is
registered in the order RDMA, AF_XDP, UDP, which is the priority order of
`choose`.

| Entry   | `supported`                                                                 | `addressable`                                   | Record blob                                                       |
|---------|-----------------------------------------------------------------------------|-------------------------------------------------|-------------------------------------------------------------------|
| UDP     | Every host.                                                                 | Every cluster.                                  | None.                                                             |
| AF_XDP  | `is_af_xdp_supported()`, `is_xdp_supported()` and an XDP mode of `SKB` or better. | One process per queue set (below).       | Nine bytes: a flag byte (bit 0: steered) and the queue mask, big-endian. |
| RDMA    | `interface().is_rdma_supported()`.                                          | Every cluster.                                  | Thirty bytes: the default port's image, the atomic flag, the Ethernet flag, the four geometry numbers. |

All three entries set `one_process_per_host` to false. The geometry numbers
and the queue mask go through `net::wire::put_u16` / `put_u64` on the way
out and `get_u16` / `get_u64` on the way in. A blob of the wrong size is
refused by `parse_capabilities` (`ConfigError`, `peer-record`).

### Payload limits

Every `create_packet` checks the payload against what the backend carries in
one packet before it slices a slot or a frame (`backends::check_payload`,
`include/backends/payload_limit.h`). The refusal is a `ConfigError`
(`payload-too-large`) naming the payload, the limit and what the limit is.

- **UDP**: the arena slot less the eight-byte [frame header](net.md#frame-header), 1492 bytes at the default geometry. A datagram above the MTU is fragmented by the kernel, so the slot is the limit. A slot above the MTU is refused at construction (`slot-exceeds-mtu`).
- **RDMA**: the slot less the frame header, 1492 by default and 4088 under a 4096-byte `Options::arena.slot_bytes`. The unicast queue pairs segment at the path MTU. The group multicast keeps the active MTU's bound (below).
- **AF_XDP**: `afxdp::payload_limit(mtu, frame)`, which is `min(mtu, frame - 14) - 20 - 8 - 8` (`include/backends/afxdp/frame_limit.h`): 1464 at a 1500-byte MTU. The MTU is read once from the interface at construction (`NetworkInterface::mtu()`). A slot above the UMEM frame is refused at construction (`invalid-option`), a slot above the MTU too (`slot-exceeds-mtu`); the slot does not set the payload limit.

### The receive contract {#receive-contract}

A backend receives through five methods, the ones the loop is built on and
the ones a new backend implements:

| Method                     | Contract |
|----------------------------|----------|
| `poll(max, sink)`          | Deliver up to `max` frames to the `FrameSink`, one virtual call per frame, **without blocking**. Return how many **events** it delivered: the frames, plus on RDMA the one-sided completions its send-queue drain handed to the plane's handler. A one-sided batch has no frame to wait for, and the loop ends an iteration on this count. Each `net::Frame` references the backend's memory and is valid until the sink returns, unless the sink takes it (`Frame::take`): the slot is then the `Held`'s until it is dropped. Bootstrap stragglers and foreign datagrams are counted in `stats()` and dropped. |
| `readiness_fd()`           | A descriptor that becomes readable when `poll` would deliver, for the loop to block on. `-1` when the backend has none. |
| `arm_readiness()`          | Called before the loop blocks on the descriptor. Returns `true` when the caller should poll again instead of blocking. Frames may have arrived between the last `poll` and the arming (RDMA stashes the completion for its next `poll`). On AF_XDP, a refused TX wake-up may still be refused after its retry here. |
| `acknowledge_readiness()`  | Called after the descriptor read ready, before the next `poll`. RDMA takes and acknowledges the completion event. |
| `idle_policy()`            | How the loop waits for this backend's frames when nothing else is due. The loop raises it to the power level, and the most demanding of that and the armed timers' policies wins. RDMA returns `SystemConfiguration::power_level`, `HIGH_THROUGHPUT` (spin) under `AUTO`. UDP returns `BALANCED`: the loop keeps polling for `Options::balanced_grace`, 200 µs by default, after an event before it blocks. AF_XDP returns `LOW_POWER`: block at once. |

What each backend does:

- **UDP**: `poll` is one `recvmmsg(MSG_DONTWAIT)` of up to `min(max, 8)` datagrams into eight receive slots armed once in the constructor. A UDP receive slot is free the moment the delivery returns, since a re-sent received packet is copied by `sendto` synchronously. A poll therefore acquires, releases and builds nothing, unless a frame was taken: a fresh slot is then armed in its place. A batch costs one syscall and an empty socket costs one `EAGAIN`. `readiness_fd` is the data socket. The idle policy is `BALANCED`: a replica that sleeps between the messages of an exchange pays a wake-up per message, and the loop's `ppoll` would add a syscall to each. The grace keeps the loop polling through the exchange and lets an idle node block within 200 µs.
- **AF_XDP**: `poll` is one `xsk_ring_cons__peek` of `min(max, 32)` descriptors, every one of which is processed and released. A peek advances the ring's cached consumer index by the full count, so a clamp after it would skip descriptors for good: the batch is bounded before the peek. `readiness_fd` is the socket's descriptor, or an epoll set over the sockets of the set when there are several.
- **RDMA**: `poll` dispatches the stashed completion if any, then one `ibv_poll_cq` of `min(max, 32)` on the receive queue, then the one send-queue drain. The drain runs on every poll while a one-sided operation is outstanding, and once in the first poll after a post that delivers no frame. `readiness_fd` is the receive queue's completion channel. `arm_readiness` is `ibv_req_notify_cq` plus one `ibv_poll_cq(1)` whose result is stashed: a completion that landed before the arming raises no event. `acknowledge_readiness` is `ibv_get_cq_event` and its acknowledgement. The idle policy is `SystemConfiguration::power_level`, `HIGH_THROUGHPUT` by default: the RDMA receive spins, and blocking on the channel roughly doubles the latency of an idle wait. `BALANCED` polls for the grace then blocks on the channel; `LOW_POWER` blocks at once. A loop that blocked may leave an event armed and never read when it stops. That holds nothing: the kernel discards the unread events of a queue when the queue is destroyed, and every event the loop reads is acknowledged at once. `RdmaSendDrain.ABlockingRdmaLoopsLeftoverEventDoesNotHoldTheShutdown` pins it by manufacturing the leftover event. A destroy that still fails is a WARNING (`CompletionQueue::Deleter`), never silent.

The conformance suite (`tests/support/conformance.h`) runs the same
assertions on every backend: UDP over `lo` and the io_uring example in the
unit binary, RDMA and AF_XDP in the privileged one. The descriptor signals
with frames pending; `poll(8)` delivers at most eight and, over enough calls,
exactly a burst of twenty; an idle `poll` returns `0` without blocking.
`conformance_capabilities` checks the capability objects against the facade's
accessors, `conformance_frames` the held frames (below).

A program receives through `Commpass::run()`, `Commpass::step(timeout)` with
its routines, or `Backend::poll(max, sink)` with a sink of its own. The
library copies no received frame.

**The re-post by ownership.** A backend builds every frame it delivers through
the base's `frame_for(sender, packet, slot)`, which names the backend as the
slot's owner (`net::SlotOwner`) and records the delivering thread. After the
sink returns it reads one flag (`consumed(frame)`: was the frame taken?) and
re-posts the slot unless it was. A taken slot comes back through `release`,
on the loop thread, into the backend's `release_slot`:

- UDP returns it to the arena's receive pool. The armed `recvmmsg` slot it sat in was replaced by a fresh one the moment it was taken. With no free slot in the pool the re-arm throws `ConfigError` (`capacity`).
- AF_XDP returns the UMEM frame to the pool the fill ring draws from.
- RDMA re-posts the receive (`repost_receive`).

A release from another thread is counted (`Stats::leaked_releases`), not
honoured. A held frame is read, not re-sent: a transmit of its packet
throws `LogicError` (`held-frame-sent`) on every backend. Its slot
would otherwise go to the TX ring or a re-send request while the holder reads
it.
`conformance_frames` takes the first four frames of a burst on every backend
and checks four things. No later frame lands in a held slot. The held frames
read as they did after the later polls. Dropping the `Held`s brings
`held_slots()` to zero without a leaked release. The receive path delivers a
second burst in full afterwards.

## UDP

Class: `commpass::backends::udp::Backend`
([header](https://github.com/swystems/commpass/blob/main/include/backends/udp/backend.h),
[impl](https://github.com/swystems/commpass/blob/main/src/backends/udp/backend.cpp)).
It implements `backends::Multicast` itself.

Members:

```cpp
static constexpr std::size_t RECEIVE_SLOTS = 8;      // datagrams per poll, slots armed once
system::Cluster   &m_cluster;
mem::BufferedArena m_arena;
net::Socket        m_socket;        // SOCK_DGRAM, AF_INET
std::function<xdp::Dispatcher &()> m_dispatcher;   // the interface's dispatcher; empty: no offload
std::unique_ptr<backends::Offload> m_offload;      // the XdpOffload over it, built on the first offload()
std::uint16_t      m_port;          // Options::port: this process's own
MulticastByPort    m_multicast;     // the cluster-wide decision and its reason
std::optional<net::IpAddress> m_group;             // the group joined in GROUP mode
unsigned           m_ifindex;       // the interface the group was joined on
system::NetworkInterface *m_interface{nullptr};    // for the steering rule's removal
std::optional<unsigned> m_steering_location;       // the ntuple rule's location, when the NIC took one
std::vector<std::pair<net::IpAddress, std::uint16_t>> m_loop_destinations;   // the unicast loop's endpoints
std::array<std::size_t, RECEIVE_SLOTS> m_receive_slots;   // eight RECEIVE slots armed once,
std::array<mmsghdr, RECEIVE_SLOTS>     m_msgs;         // with their recvmmsg headers
std::array<iovec, RECEIVE_SLOTS>       m_iov;
std::array<sockaddr_in, RECEIVE_SLOTS> m_from;
```

The socket is a plain UDP socket bound to the local interface and to **this
process's own port**: `cluster.local().port()`, which is
[`Options::port`](../programming-model/lifecycle.md#peer-addresses)
(default `constants::DEFAULT_PORT`, 13254). Discovery bound the same port
first and advertised it in the discovery record; `discovery::exchange` uses
it next (RDMA only); then this backend takes it over for good. Several
commpass processes can thus share a host, each addressable at its own port.
`BufferedArena` (see [Memory & buffers](memory.md#bufferedarena)) provides the
receive, send and landing slots that `create_packet` and the receive loop
use.

The constructor also enlarges the socket's kernel receive and send buffers to
`Options::udp_socket_buffer` (default 16 MB; `0` opts out). An inbound burst
then queues in the kernel instead of being dropped while the single-threaded
run loop is busy; a dropped datagram costs the application's retransmission
timeout. `Socket::set_receive_buffer` / `set_send_buffer` try the privileged
`SO_RCVBUFFORCE` / `SO_SNDBUFFORCE` first, which are exempt from
`net.core.rmem_max` / `wmem_max`, and fall back to the capped variants. They
return the kernel's readback, which reports **double** the granted request.
The backend logs the effective sizes at DEBUG and warns, naming the sysctl to
raise, when the grant was clamped. With `SystemConfiguration::queues` set, UDP
steers its port to the first queue by an ntuple rule (`backends::port_rule`;
a NIC that refuses is a warning) and removes the rule at destruction.

| Operation         | What happens |
|-------------------|--------------|
| `create_packet`   | Acquires a SEND slot from the arena and returns a `Packet<ViewBuffer>` over it with the frame header zeroed. No other header: the backend uses raw `sendto` with the destination IP. The `peer` overload ignores the position. |
| `transmit`        | `send_one`: `sendto(fd, bytes, ..., MSG_DONTWAIT, net::socket_address(ip, port))` to the remote's `default_ip()` on **the remote's own `port()`**, off its discovery record (`Cluster::remote(peer)`). The packet must be a slot of this backend's arena (`find_buffer`: `LogicError`, `foreign-buffer`). Returns `false` when the kernel refuses the datagram now: the slot is freed and `stats().send_drops` incremented. The refusals (`refused_now`): `EAGAIN` / `EWOULDBLOCK`, `ENOBUFS`, `ENOMEM`, `ENETUNREACH`, `EHOSTUNREACH`, `ENETDOWN`, `EPERM`, `ECONNREFUSED`, `EMSGSIZE`, or `EINTR` twice. Any other errno is `EnvironmentError` (`socket-io`): the socket is gone under the library. |
| `transmit_broadcast` | One datagram to the limited broadcast address (`255.255.255.255`), addressed to *this* process's port. The unicast loop over the peers when their ports differ (the decision below). |
| `Multicast::transmit` | By the cluster-wide decision `backends::decide_multicast_by_port` (`include/backends/multicast_by_port.h`, shared with AF_XDP), taken once at construction from the option and the records and logged at INFO. GROUP: one datagram to `Options::udp_multicast_group`, which the socket joined on the cluster interface at construction (`IP_MULTICAST_IF`, TTL 1, the loop off, `IP_ADD_MEMBERSHIP`) and leaves at destruction. BROADCAST: the limited broadcast, as `transmit_broadcast`. UNICAST_LOOP: one datagram per peer at its own endpoint, whenever any peer's port differs from this process's, since one datagram cannot reach two ports. A group outside `224.0.0.0/4` is refused at `init` (`udp-multicast-group`); an interface that refuses the join refuses the backend with the same code. A stranger's datagram to the group and port is dropped by the source-endpoint check, like a broadcast's stranger. |
| `poll`            | One `recvmmsg(MSG_DONTWAIT)` of up to `min(max, 8)` datagrams into the eight slots armed once. For each, `deliver` resolves the **(source IP, source port)** tuple to a position (`Cluster::discovered_position`) and classifies the bytes. It then checks the frame header's sender against the position: a frame naming another position is dropped and counted. It constructs a `Frame<ViewBuffer>` over exactly the header's length and delivers it to the sink. `readiness_fd` is the socket. |
| `multicast()`     | The object itself in the GROUP and UNICAST_LOOP modes (`is_group()` true for the group). Null in BROADCAST, where the limited broadcast is the one transmission. |
| `remote_memory()` / `one_sided()` | Null: RDMA planes. `Commpass::remote_memory()` and `one_sided()` throw `ConfigError` (`plane-unsupported`). |
| `offload()`       | The `XdpOffload` over the interface's dispatcher, built on the first call: the kernel-side routines run before the socket. Null when the backend was built without a dispatcher (a test's). |

Two consequences of sharing one port between discovery and data:

- **`broadcast` reaches same-port peers only.** A single datagram cannot carry several destination ports, so a cluster whose processes bound *different* ports takes the unicast loop. Uniform deployments, every single-process one included, are unaffected. The primitive stays a single datagram on purpose: the `*_mcast_fp` examples measure exactly that collapse of N unicasts into one.
- **Late bootstrap datagrams land here.** A peer's reply to our hello can arrive after we left the discovery loop. It comes from a known `(ip, port)` and would otherwise reach the routines as a payload. The receive path classifies every datagram by its first byte (`net::classify`, `net/frame_filter.h`). `0xC5` is a [frame](net.md#frame-header), dispatched with the length its header names. A valid [`OobHeader`](serialization.md#the-out-of-band-header), with our magic, our version and one of our two phases, is a bootstrap straggler, counted and dropped. `discovery::exchange` shares the port, so its stragglers get the same treatment. Anything else is foreign, counted and dropped, as is a frame whose sender is not the endpoint's position. The counters are `Backend::stats()`: `stragglers`, `foreign`, the sends the kernel refused (`send_drops`) and the `recvmmsg` errors the loop recovered from (`receive_errors`). Those errors are `ECONNREFUSED`, `ENETDOWN`, `ENOMEM` and `ENOBUFS`; any other errno is `EnvironmentError` (`socket-io`). One straggler is answered, not only dropped: a late **discovery hello** (the DISCOVERY phase, the initial flag, a record's size) from a known peer. It gets the record discovery sent (`Cluster::local_record`) as a reply carrying the reply flag, through `discovery::answer_late_hello`. The discovery rounds use the same helper for the same case. A peer that missed this node's last reply would otherwise ask forever, and its cluster would wait on it forever. The classification runs on the AF_XDP and RDMA receive paths too. Only the UDP socket and the io_uring example answer the late hello.

UDP is the universal fallback: no XDP, no kernel bypass, no special NIC
features. Kernel-side routines still work, because the XDP dispatcher
attaches to the interface independently of the socket: one XDP program per
interface and process, shared by the instances that need it.

## AF_XDP

Class: `commpass::backends::afxdp::Backend`
([header](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/backend.h),
[impl](https://github.com/swystems/commpass/blob/main/src/backends/afxdp/backend.cpp)).
Pulls in these helpers under the same namespace:

- `afxdp::Umem`: the UMEM region, its pool of free frames, the FILL ring and the COMPLETION ring shared with the kernel. See [`umem.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/umem.h).
- `afxdp::Socket`: the `xsk_socket` plus its RX and TX rings. See [`socket.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/socket.h).
- `RingProd`, `RingCons`: type aliases for `xsk_ring_prod` / `xsk_ring_cons` ([`rings.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/rings.h)). A producer ring is one user space fills, a consumer ring one the kernel fills.
- `backends::port_rule` ([`port_rule.h`](https://github.com/swystems/commpass/blob/main/include/backends/port_rule.h), shared with UDP), `resolve_queue_set` ([`queue_set.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/queue_set.h)), `payload_limit` ([`frame_limit.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/frame_limit.h)) and `afxdp_kernel_warning` ([`kernel_rule.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/kernel_rule.h)): the pure decisions the constructor takes. The queue set, the payload limit and the kernel rule each have a unit test.

Members:

```cpp
system::Cluster          &m_cluster;
system::NetworkInterface &m_interface;
afxdp::Umem               m_umem;
afxdp::QueueSet           m_queue_set;      // the queues this instance binds, resolved at construction
std::vector<std::unique_ptr<afxdp::Socket>> m_sockets;   // one per queue of the set over the one UMEM
int                       m_epoll{-1};      // the readiness over several sockets (-1 with one)
std::size_t               m_next_socket{0}; // the socket the next poll starts from (round-robin)
uint64_t                  m_rx_frame_in_callback{UINT64_MAX};   // the frame handed to a receive callback,
bool                      m_rx_frame_sent{false};               // and whether the callback sent it
bool                      m_rx_frame_taken{false};              // or took it: the fill ring does not get it back
unsigned                  m_mtu;            // the interface's MTU, read once
std::size_t               m_payload_limit;  // payload_limit(m_mtu, the frame)
std::optional<unsigned>   m_steering_location;  // the ntuple rule's location, removed at destruction
std::string               m_limit_where;    // the refusal's words, formatted once
std::uint16_t             m_port;           // this process's port, every frame's source
MulticastByPort           m_multicast;      // the cluster-wide decision by the peers' ports
std::function<xdp::Dispatcher &()> m_dispatcher;   // the interface's dispatcher, kept for the offload
std::unique_ptr<backends::Offload> m_offload;      // the XdpOffload over it, built on the first offload()
```

`using Headers = HeadersTuple<EthernetHeader, IpHeader, UdpHeader, FrameHeader>;`
encodes the wire format the backend constructs: raw Ethernet, IP and UDP
written into the UMEM frame, then the frame header. A received frame is
attributed to a sender by the **(source IP, UDP source port)** tuple read out
of those parsed headers, the same key the UDP backend uses. The source port
is the peer process's own, and the position it resolves to is checked against
the frame header's sender.

!!! warning "One process per queue set"
    An `xsk_socket` owns an interface queue. Two AF_XDP processes on one host
    can share the interface only when each has queues of its own and the NIC
    sends each its flows. That means both steered (an ntuple rule per port) on
    disjoint queue sets. One process per host stands where the NIC does not
    steer.
    The port is not a limit. Every frame this backend builds carries *this*
    process's port as UDP source and the peer's port (from its discovery
    record) as destination. The instance's XDP redirect hands it the frames
    addressed to this process's port. The steering rule steers that port to
    the set's queue and is removed when the backend is destroyed
    (`NetworkInterface::remove_ntuple` at the location `add_ntuple`
    returned). The receive path resolves the sender by the `(ip, port)` tuple
    the frames carry.

    The AF_XDP entry's `addressable` rule reads the records. Two records of
    one IP are addressable only when both carry a steered queue set (the
    AF_XDP blob, [Serialization](serialization.md#discoveryrecord)) and the
    sets are disjoint. A record without the blob counts as unsteered. The rule
    reports `AF_XDP` unusable otherwise, with the reason said once at WARNING
    naming the two records and their sets. Automatic selection then falls
    through to RDMA or UDP identically on every node. An explicit
    `Options::backend = AFXDP` is then refused by `Commpass::init` after
    discovery with `ConfigError` (`backend-unavailable`). The entry's
    `one_process_per_host` flag is off: the rule is the records'.

At construction the backend also checks the kernel rule the provisioning play
encodes. On the `mlx5_core` driver with a kernel before 6.17 it logs a
warning naming `mlx5e_post_rx_wqes` and the HWE kernel
(`afxdp::afxdp_kernel_warning`). A warning, not a refusal: the rule names a
driver bug, and the VM runs AF_XDP on 6.8 over virtio.

### UMEM

The pool is page-aligned memory from `posix_memalign`, owned by an
`OwnedBuffer` whose deallocator is `free()`.

The frame count comes from `Options::afxdp_umem_frames` (default 4096). It
must be a power of two of at least 4096, twice libxdp's default ring size
(`ConfigError`, `invalid-option`); one 4 KB page per frame. The fill ring is
sized to the frame count, the completion ring to libxdp's default. Each
socket's RX ring is sized to half the pool, its TX ring to libxdp's default.
The sockets keep **half** the pool posted for receive, each its share
(`afxdp_umem_frames / 2 / sockets`) on its own fill ring. Each receive pass
returns processed frames to the shared free pool and then **tops its fill
ring back up toward its share** (`Socket::replenish_fill_ring`). The top-up
leaves an eighth of the pool as a floor for transmissions. The regulation
matters at saturation. A standing backlog parks most receive frames in the RX
ring, and a naive drain-coupled 1:1 repost would pin the posted level near
the batch size (about 32 entries). The NIC would then drop in hardware
(`rx_out_of_buffer`) on any scheduling hiccup.

`Umem` owns one large page-aligned `OwnedBuffer` divided into fixed-size
frames (`DEFAULT_FRAME_SIZE = XSK_UMEM__DEFAULT_FRAME_SIZE`, 4096). The
free-frame list is a `std::vector<uint64_t>` of offsets into the buffer:
`acquire_frame()` pops, `release_frame(address)` pushes the frame's base
(`frame_base` masks the headroom a descriptor's address points past). This
pool is **not** thread-safe: the UMEM construction, the socket's paths and
the backend's `release_slot` use it, on the loop thread.

```text
       +-----+-----+-----+ ... +-----+
UMEM:  |frm 0|frm 1|frm 2|     |frm N|
       +-----+-----+-----+ ... +-----+
        \           /
         FILL ring       ← user pushes available frames (Umem::fill_ring)
                        → kernel pops, fills with rx data, pushes RX
         RX ring         → user pops descriptors of received frames (Socket)
         TX ring         → user pushes descriptors of frames to send (Socket)
         COMPLETION ring → kernel pushes after tx complete; user pops
                          and re-frees frames (Umem::completion_ring)
```

### Socket

`afxdp::Socket` owns the `xsk_socket`, the RX and TX rings, the fill and
completion rings it drives (`m_fill_ring`, `m_completion_ring`), plus a
reference to the shared `Umem`. The backend holds **one socket per queue of
its set**. The first is created with `xsk_socket__create` on the UMEM's own
fill and completion rings (`Rings::UMEM`) and is the one that sends. The
others are created with `xsk_socket__create_shared` on rings of their own
(`Rings::OWN`) and receive only. Each keeps its share of the UMEM's receive
half posted on its fill ring (`afxdp_umem_frames / 2 / sockets`; the UMEM
pre-posts nothing). With many queues raise `Options::afxdp_umem_frames`,
since a queue's burst tolerance is its share: 128 frames per socket on a
sixteen-queue NIC at the default. The [`SocketRedirect`](xdp.md) sub-program
of the dispatcher, one per instance, redirects the frames addressed to this
process's port into the socket of the queue they arrived on. Each socket
registers itself in the program's XSK map under its queue
(`xsk_socket__update_xskmap`). Every socket sets `SO_BROADCAST`. With several
sockets the readiness descriptor is an epoll set over theirs. `poll` serves
them round-robin from the socket after the last poll's first, up to the
loop's budget in all.

Notable internal constants:

| Constant         | Value | Notes |
|------------------|-------|-------|
| `MAX_BATCH_SIZE` | `32`  | The most descriptors one `poll` peeks (the loop asks for 8); `tx` submits one descriptor per call. |
| `XDP_FLAGS`      | `0`   | The socket's `xdp_flags` are this value with the interface's XDP mode (`xdp_support()`) ORed in; `libbpf_flags` is `XSK_LIBXDP_FLAGS__INHIBIT_PROG_LOAD`, since the dispatcher is the program. |
| `BIND_FLAGS`     | `XDP_USE_NEED_WAKEUP` | `xsk_socket__create` bind flags. Lets the kernel set `XDP_RING_NEED_WAKEUP` on the TX and FILL rings, so user space can skip the `sendto` wake-up when the kernel is already draining. Orthogonal to the copy / zero-copy choice, which the kernel picks. |
| `KICK_REFUSALS`  | `ENOBUFS`, `EAGAIN`, `EBUSY`, `ENETDOWN` | The errnos a refused TX wake-up comes back with (below); any other is the socket gone. |
| `RX_WAKEUP_REFUSALS` | `EAGAIN`, `EWOULDBLOCK`, `EINTR`, `ENOBUFS`, `EBUSY` | The errnos a fill ring wake-up comes back with when the kernel has nothing to receive: not failures. |
| `KICK_RETRY_EVERY` / `KICK_REFUSED_WARN_AFTER` | 100 µs / 1 s | A refused wake-up is retried at most that often; a streak that long is said once at WARNING. |
| `FRAME_WAIT_SPINS` | 10⁸ | The completion passes `wait_for_free_frame` makes before it gives the pool up for lost (`ConfigError`, `capacity`). |

Checksums: every frame carries an IPv4 header checksum computed in software
(`IpHeader::checksum()`) and a zero UDP checksum, which is "none" for UDP
over IPv4 and every receiver accepts. There is no offload probe and no
software UDP sum.

#### TX wakeup

After `xsk_ring_prod__submit`, `tx()` runs `complete_tx`, whose `kick` issues
one `::sendto(fd, nullptr, 0, MSG_DONTWAIT, …)` **only when**
`xsk_ring_prod__needs_wakeup(&m_tx)` reports the ring wants it, or the last
one was refused; then it reaps the completion ring. The socket binds with
`XDP_USE_NEED_WAKEUP` (`BIND_FLAGS` above), which lets the kernel raise
`XDP_RING_NEED_WAKEUP` on the TX ring exactly when a kick is required. On
zero-copy sockets that are already draining, the per-send `sendto` syscall
is thus skipped. Without any wake-up the descriptor can sit in the TX ring
indefinitely on copy-mode sockets (a `virtio` NIC, mlx4). The gate is what
makes the wake-up cheap on zero-copy while keeping it reliable on copy mode.

A copy-mode kernel takes one **batch** of the ring per `sendto` and comes
back with `EAGAIN` for the rest: that is progress, not a refusal. The kernel
publishes its consumer index on the TX ring only once its view of the ring
ran dry. A batch with frames still waiting therefore shows on the completion
ring alone: its producer index, written per completed frame, moved during the
call. `kick` reads that index around the call. When it moved, the retry is
armed at `KICK_RETRY_EVERY` without counting a refusal, and the rest is
handed over at the limiter's pace by the next polls. The kernel may
**refuse** the wake-up for a moment: `sendto` comes back with one of
`KICK_REFUSALS` and nothing completed during the call. The device's queue is
busy, a buffer short, or the link in a flap. The submitted descriptors then
sit in the ring until the kernel is asked again: at the next `poll`, and in
`arm_readiness` before the loop blocks. A refusal is counted once per streak
(`Stats::tx_wakeups_refused`); a streak of `KICK_REFUSED_WARN_AFTER` is said
once at WARNING.

#### Fill ring wakeup and the kernel's statistics

The flag works for the fill ring as it does for the TX ring. When the kernel
stopped receiving for want of frames it raises `XDP_RING_NEED_WAKEUP` on the
fill ring and waits to be told the ring holds some again. After every submit
on the fill ring, the batch's direct repost and the regulated top-up
`replenish_fill_ring` alike, the socket asks the ring
(`xsk_ring_prod__needs_wakeup`). When it asks, the socket kicks the kernel
with a zero-length `recvfrom(MSG_DONTWAIT)` (`rx_wakeup`), at most once per
`KICK_RETRY_EVERY`. A zero-copy kernel clears the flag in its NAPI, and a
spinning loop's empty polls would each send another until it ran. The errnos
of `RX_WAKEUP_REFUSALS` are the kernel's "nothing to receive" and count as a
wake-up sent (`Stats::rx_wakeups`); any other errno is the socket gone. A poll
that received nothing refills a drained ring too (`service_fill_ring`). A
burst the kernel dropped for want of frames, followed by silence, would
otherwise leave the fill ring empty and the socket deaf. `arm_readiness`
services every socket's fill ring before the loop blocks.

At its destruction the socket reads `XDP_STATISTICS` and says it once. The
line goes at WARNING when the kernel dropped frames, saw an invalid RX
descriptor, or found the RX ring full or the fill ring empty. A TX wake-up
refused during the run raises it to WARNING too. It goes at DEBUG otherwise.
It is what a lost echo looks like from the receiver, in the cells' logs.

### Operations

| Operation         | What happens |
|-------------------|--------------|
| `create_packet`   | Waits for a free UMEM frame (`Socket::wait_for_free_frame`: completions reaped until one comes back) and acquires one. Returns a `Packet<ViewBuffer>` sized for the requested payload plus the Ethernet, IP and UDP headers, the headers reserved and not formed. The send forms them once, so a packet created for a peer and one created bare for a broadcast go the same way. The `peer` overload runs `require_peer` first. |
| `transmit`        | Checks the packet is a frame of this backend's UMEM (`LogicError`, `foreign-buffer`) and not a held frame (`held-frame-sent`). `send_generic` then forms all three headers. Ethernet: reset, source MAC, destination MAC, type IP. IPv4: reset, source, destination, protocol UDP, total length, checksum. UDP: reset, this process's port as source, the peer's as destination, length, no checksum. It puts a TX descriptor in the first socket's ring (`Socket::tx`) and kicks the kernel when the ring asks. Returns `false` when the TX ring is still full after one pass over the COMPLETION ring: the frame goes back to the pool and `stats().send_drops` is incremented. `send_generic` never assumes a pre-formed packet. A broadcast hands it a frame whose headers were never written, and a UMEM frame is not zeroed. |
| `transmit_broadcast` | One L2 broadcast frame (`ff:ff:ff:ff:ff:ff` / `255.255.255.255`) to this process's port through the same `send_generic`, which reaches the peers that bound that port. When any peer's port differs, one frame per peer at its own port (`send_loop`). Every remote but the last gets a copy of the packet in a frame of the UMEM, since the ring takes a frame's ownership; the last gets the packet itself. The decision is the UDP backend's (`decide_multicast_by_port` without a group), taken at construction and logged. `Multicast::transmit` maps here: this backend has no group. |
| `poll`            | The sockets of the set served round-robin up to `max` in all. Each `Socket::poll`: a pending wake-up retried, one peek of `min(max, 32)` RX descriptors, every one processed and released. `deliver_or_drop` parses the headers and classifies the bytes behind them by the same rule as UDP. A frame is delivered with exactly the header's length; a straggler or foreign bytes are counted and dropped. It resolves the sender by the (IP, port) tuple, checks it against the header's sender, and hands the sink the frame. Each frame goes back on the fill ring, or a fresh frame does when the sink sent or took it; `replenish_fill_ring` regulates the ring from the free pool. `readiness_fd` is the socket's, or an epoll set over the set's sockets. |
| `multicast()` / `remote_memory()` / `one_sided()` | Null: the L2 broadcast is the one transmission, and the planes are RDMA's. |
| `offload()`       | The `XdpOffload` over the interface's dispatcher, built on the first call: the kernel-side routines run before the redirect. |

### The queue set {#queue-set}

`SystemConfiguration::queues` is the request. The backend resolves it at
construction into its **queue set** (`afxdp::QueueSet`,
`afxdp::resolve_queue_set(request, steerable, rx_queues)`,
`include/backends/afxdp/queue_set.h`) against two facts of the NIC. One:
whether it takes ntuple rules (`NetworkInterface::ntuple_rule_count()`; mlx5
does, mlx4 and virtio do not). Two: how many RX queues it has
(`rx_queue_count()`: the combined or the rx channel count, one where the
driver reports none).

| request | the NIC steers | the NIC does not steer |
|---|---|---|
| empty | queue 0, the port's rule steering to it | every RX queue (one is `{0}`) |
| one queue | that queue, the rule steering to it | that queue only when it is the NIC's one queue; else refused |
| several queues | refused: one flow goes to one queue, the rule cannot split it | accepted when they are every queue of the NIC; a proper subset is refused, since it misses the flows RSS places elsewhere |
| a queue the NIC lacks, or past 63 | refused | refused |
| any request, on a NIC of more than 64 RX queues | as the rows above | refused, even for an empty request: a set names at most 64 queues, so reduce the channels or steer |

Every refusal is `ConfigError` (`queues`) naming the request, the NIC's
facts and the reason. With steering the constructor installs the rule through
`NetworkInterface::add_ntuple` (`backends::port_rule(<this process's port>)`:
the destination port with every bit significant, nothing else). It throws
`ConfigError` (`queues`) when a NIC that takes rules refused this one. Without
steering a NIC with several queues gets one socket per queue, so every flow
is seen wherever RSS places it. The resolved set is logged at INFO. With
several sockets the interrupts' placement is left to the host: a spinner on
one core cannot take sixteen vectors. With one socket the queue's interrupt
is placed by the `run()` prologue ([the queue's interrupt](nic.md#queue-interrupt)).
Two instances on one interface need steering and disjoint sets, decided from
the records ([Programming model → Backends](../programming-model/backends.md)).

### Frame ownership on re-transmit

A received frame belongs to the fill ring once the callback returns: the
receive path reposts every drained frame. A callback that sends the received
packet back (`pingpong`'s echo, the `ack` routine) puts the same UMEM frame
on the TX ring. Reposting it as well would let the NIC receive a new packet
into a frame the TX side had not read yet. The backend remembers the frame
handed to the callback (`m_rx_frame_in_callback`). It is the backend's, not
the delivering socket's, since every send goes through the first socket while
a frame arrives on any of the set. A `tx` of that frame marks it
(`m_rx_frame_sent`). The receiving socket then puts a fresh frame from the
pool into the reserved fill-ring slot instead (`replacement_frame`), and the
frame comes back to the pool through the completion ring. A frame a routine
**took** (`net::Frame::take`) is treated like a sent one. The socket reads the
backend's `consumed` flag after the sink (`m_rx_frame_taken`), and the
reserved fill-ring slot gets a replacement from the pool. The UMEM frame stays
the holder's until its `net::Held` dies. `release_slot` then returns it to the
pool the fill ring draws from. The RDMA receive path leaves a taken slot off
the queue the same way and re-posts it at the release (`repost_receive`).

### XDP attach

`insert_afxdp_program` runs at construction. It asks the interface's
[`xdp::Dispatcher`](xdp.md) for the [`SocketRedirect`](xdp.md) sub-program
of this process's port (`emplace_afxdp_program(port)`), which the dispatcher
attaches in its highest free slot. The program is embedded
(`src/xdp/socket_redirect.c`); the instance's port is a word of its
read-only data, set before the load, so no compiler runs for AF_XDP. Each
socket then binds itself into the program's XSK map
(`xsk_socket__update_xskmap`). Any registered kernel-side routine shares the
same dispatcher, which has `MAX_PROGRAMS = 16` slots in all.

## RDMA

Class: `commpass::backends::rdma::Backend`
([header](https://github.com/swystems/commpass/blob/main/include/backends/rdma/backend.h),
[impl](https://github.com/swystems/commpass/blob/main/src/backends/rdma/backend.cpp)).
It implements `backends::OneSided`, `backends::Multicast` and
`backends::RemoteMemory` itself.

Members:

```cpp
const system::Cluster &m_cluster;
mem::BufferedArena     m_arena;      // the arena: its three areas are the context's regions
UCContext              m_context;    // the two-sided data path (UD is dormant, below)
std::unique_ptr<MulticastChannel> m_multicast;  // the hardware group, when the cluster decided so
SendFanout             m_send_fanout, m_retx_fanout;  // the completions a broadcast's slot owes
std::size_t            m_first_group_slot;  // the first RECEIVE slot of the group's range
std::string            m_multicast_status;      // what the constructor decided about the group
async::Policy          m_wait;              // the idle policy (SystemConfiguration::power_level)
std::unique_ptr<ReadChannel> m_read;  // the one-sided plane's RC pairs
AtomicByteOrder        m_atomic_order; // decided by the probe at construction
LandingRing            m_landing;      // which landing word each one-sided operation owns
std::optional<ibv_wc>  m_stashed;      // the completion arm_readiness took off the queue
std::function<void(const OneSided::Completion &)> m_handler;   // the plane's completion handler
bool                   m_awaiting;     // a blocking wait is in progress (nested-wait)
std::uint64_t          m_one_sided_outstanding;   // one-sided posts not yet completed
std::size_t            m_posts_since_drain;       // posts since the send queue was last drained
std::array<ibv_wc, 32> m_receive_wc;      // the receive queue's completions of one poll
std::optional<std::uint16_t> m_awaited_slot;      // the slot a blocking verb waits for, and its outcome
bool                   m_awaited_done, m_awaited_ok;
std::optional<std::size_t>   m_awaited_read;      // the local slot a RemoteMemory::read waits for
bool                   m_awaited_read_done, m_awaited_read_ok;
```

The arena's three areas are registered as three regions by
[`BaseContext`](#context-uc-vs-ud). The receive and send areas are one region
with local access only. The landing area is its own region with remote read
and write: its key is what the handshake advertises, so a peer can reach the
landing slots and nothing else. The atomic word plane is a region apart
(below). Each `ViewBuffer` slice is the target of one `ibv_post_send` /
`ibv_post_recv`.

`UCContext::Headers = HeadersTuple<FrameHeader>`: a UC frame is the
eight-byte [frame header](net.md#frame-header) and the payload. The queue
pair number names the pair it arrived on, which must agree with the header's
sender. A frame received through the multicast group carries the Global
Routing Header (`struct ibv_grh`, 40 bytes) the fabric prepends before it
(`Backend::MulticastHeaders = HeadersTuple<GRHeader, FrameHeader>`). Re-sending
such a frame posts from the frame header on (`wire_of`).

### Context: UC vs UD

A *context* groups the ibv resources for a transport flavour.

| Context     | Header | ibverbs transport | Sender identification |
|-------------|--------|-------------------|-----------------------|
| `UCContext` | [`context/uc_context.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/context/uc_context.h) | Unreliable Connection: one QP per remote, one Shared Receive Queue (SRQ) for all receives. | The local queue pair number the completion carries; `m_local_qpn_to_remote_pos` maps it to the peer's position. |
| `UDContext` | [`context/ud_context.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/context/ud_context.h) | Unreliable Datagram: one QP for everything, one address handle per remote. | The sender's queue pair number (`wc.src_qp`), learned in the QPN round; a datagram from a pair nobody announced is dropped. |

Both inherit
[`BaseContext`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/context/base_context.h),
which owns:

```cpp
const system::Cluster &m_cluster;
PendingSlots           m_pending_receive_request;   // one flag per slot of the receive pool: posted and not completed
int                    m_send_flags;             // IBV_SEND_SIGNALED
const system::NetworkInterface &m_interface;
mem::BufferedArena    &m_arena;
unique_ptr<ibv_context, ibv_close_device>   m_context;
unique_ptr<ibv_pd,      ibv_dealloc_pd>     m_pd;
unique_ptr<ibv_mr,      ibv_dereg_mr>       m_mr;          // the receive and send areas, local access
unique_ptr<ibv_mr,      ibv_dereg_mr>       m_passive_mr;  // the landing area, remote read and write
unique_ptr<std::uint64_t[]>                 m_atomic_region; // the atomic word plane
unique_ptr<ibv_mr,      ibv_dereg_mr>       m_atomic_mr;
bool                                        m_atomic_capable;  // the device probe and the flagged registration
unique_ptr<ibv_comp_channel, ibv_destroy_comp_channel> m_receive_channel;
CompletionQueue                             m_receive_cq;     // bound to the channel
CompletionQueue                             m_send_cq;
```

The base class implements `create_receive_request(slot)` and
`create_send_request(peer, buffer[, id])` as wrappers around the virtual
`post_receive` / `post_send` of the derived class, with the bookkeeping of
`m_pending_receive_request`. It declares the bootstrap rounds' payload sizes
once (`UD_QPN_ROUND_BYTES` 4, `UC_HANDSHAKE_BYTES` 16,
`READ_HANDSHAKE_BYTES` 20), with their distinctness asserted (below).

**The depths follow the geometry** (`Options::arena`). The arena is built
from the geometry. `BaseContext` sizes its receive completion queue to
`receive_slots` and its send completion queue to `send_slots`. `UCContext`
sizes the shared receive queue to `receive_slots` and each pair's send queue
to `send_slots`. The group's receive queue is half the receive pool and its
send queue the send pool. The landing area's `slots()` is `landing_slots`.
`remote_passive_info` lays a peer's landing slot at `base + slot × stride()`,
the stride being the slot rounded up to the cache line (1500 to 1536). That
last line is why the geometry is cluster-wide for RDMA. The backend writes
the four numbers into its record blob and refuses a peer whose blob advertised
another geometry before any queue pair is built. The refusal is `ConfigError`
(`peer-record`), naming the peer and the fields that differ: "slot_bytes 4096
here, 1500 there". A 4096-byte slot carries 4000-byte payloads over the unicast pairs
(`tests/privileged/backends/rdma_large_slot_test.cpp`).

### Queue pairs

Teardown order matters to verbs. A shared receive queue cannot be destroyed
while a queue pair still refers to it (`EBUSY`), and the protection domain
cannot be deallocated while the SRQ exists. `UCContext` therefore declares its
SRQ before its queue pairs, so the members destroy in the right order.
Likewise a completion queue refuses to destroy while a pair is attached to it.
Every holder declares its queues before its pairs, and the backend declares
the read channel and the group after its context. A refused destroy is a
WARNING of the deleter.

The three queue pair classes are ordinary owning classes. Each holds its
driver `ibv_qp` through a `unique_ptr` with the `QueuePairDeleter` of
[`queue_pair/queue_pair.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/queue_pair/queue_pair.h)
(`ibv_destroy_qp`, a failure logged at WARNING). Each is created by a static
`create` that throws `verbs-setup` when the device refuses, moves and never
copies, and offers `get` for the verbs plus its type-specific transitions and
posts. A default-constructed pair is empty (`get()` null): the per-peer tables
hold one at this node's own position.

- [`UCQueuePair`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/queue_pair/uc_queue_pair.h): `create`, `create_with_srq`, `init(port_num)`, `connect(remote, remote_qpn, port_num, sgid_index)`, `post_send`, `post_receive`. Required state transitions: RESET → INIT → RTR → RTS, driven by `init` and `connect`. `connect` builds the address handle at RTR (see [Address handles](#address-handles)). `post_send` returns `false` for a refused post; `post_receive` throws (`verbs-post`).
- [`UDQueuePair`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/queue_pair/ud_queue_pair.h): `create`, `init(port_num)`, `rtr()`, `rts()`, `post_send(.., address_handle, remote_qpn)`, `post_receive`. A send needs an address handle and the remote QPN; there is no per-peer connection state.
- [`RCQueuePair`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/queue_pair/rc_queue_pair.h): `create`, `init(port_num, remote_atomic)`, `connect` / `connect_raw` with the requester's retry policy and the one-sided depths, `post_read`, `post_cas`, `post_write`. The [READ channel](#read-channel)'s pair.

`QKEY = 0x11111111` and `DEFAULT_PSN = 0` are shared constants of
`queue_pair.h`. The first is the Q_Key every commpass UD datagram carries: a
datagram whose Q_Key differs from the receiver's is dropped by the device. The
second is the sequence number every pair starts at.

### Completion queue

[`CompletionQueue`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/completion_queue.h)
is the owning wrapper of an `ibv_cq`: created by `create(context, entries,
channel, completion_vector)`, destroyed by its deleter with a failure logged,
movable. Its `poll(callback, blocking, limit)` helper dequeues up to
`POLL_BATCH = 32` completions per `ibv_poll_cq`. With
`SystemConfiguration::queues` set, the receive completion queue is bound to
the first queue's completion vector (`BaseContext::completion_vector_for`);
a vector beyond the device's count is vector 0 and a warning.

### Work request IDs

`WorkRequestID` (in `base_context.h`) packs a `Type`, a 16-bit `queue_index`
and a 32-bit `generation` into the 64-bit `wr_id`: offsets 0, 2 and 4, a
`static_assert`ed 8 bytes. The id is process-local and never on the wire.
The completion handler decodes the type to decide whether to release the SEND
buffer, re-post the RECEIVE, retransmit, or leave the slot alone.

| `Type`        | Value | `queue_index` means | `generation` | On completion |
|---------------|-------|---------------------|--------------|---------------|
| `SEND`        | 0     | arena SEND slot | 0 | release the SEND slot |
| `RECEIVE`        | 1     | arena RECEIVE slot | 0 | deliver the frame; re-arm the slot unless it was taken (then at its release) |
| `RETX`        | 2     | arena RECEIVE slot being re-sent | 0 | release the RECEIVE slot and re-post it |
| `READ`        | 3     | the local landing slot the data landed in | 0 | end the `RemoteMemory::read` awaiting it; none awaiting: counted in `foreign_completions` |
| `ATOMIC_READ` | 4     | global landing slot (not an arena slot) | the slot's generation | free the slot; the value is already in the word |
| `ATOMIC_CAS`  | 5     | global landing slot holding the pre-swap value | the slot's generation | free the slot |
| `WRITE_1S`    | 6     | global landing slot the value was sourced from | the slot's generation | free the slot |

The last four are one-sided: they complete on the **send** CQ and own no
arena buffer. That is why they need distinct types: decoding one of them as
`SEND` would release an unrelated arena slot.

The generation is what makes the three atomic types name an **operation**
rather than a place. A landing slot is reused, so a completion abandoned by
one phase and a fresh post that took the same slot are indistinguishable by
index alone. The [landing ring](#landing-rings) stamps a generation into every
acquisition, so the stale one is recognised and dropped. Two-sided requests
carry generation 0, which the ring never issues, so the two spaces cannot
collide.

### Setup

The constructor of each context performs the ibv ladder: open the device,
allocate the PD, register the regions, create the CQs, create the QPs. It
then exchanges the per-remote setup info via
[`discovery::exchange`](cluster.md#discovery-protocol):

| Context | Exchanged |
|---------|-----------|
| UC      | A single 16-byte packed `UcHandshake` per peer: the 4-byte local QPN for that peer, the 4-byte rkey of the **landing area**, the 8-byte landing-area base address. The receive and send areas are a separate region with local access only, so a peer holding the key can reach the landing slots and nothing else. One round trip per peer. The path MTU at RTR is the local port's `active_mtu`, queried via `ibv_query_port`. |
| UD      | The local QPN (4 bytes). One round trip per peer; dormant, as the context is. |

After the exchange each pair transitions to RTR and RTS, and the receive
slots are posted: `UCContext` posts the receive area but for the group's top
half.

That exchange is plain UDP on this process's identity port
(`Options::port`). The port is free at this point: discovery has closed its
socket, and this backend owns no UDP socket of its own. It addresses each peer
at its advertised port, so several RDMA processes can bring up their contexts
on one host. See [Cluster → Discovery protocol](cluster.md#discovery-protocol).

`rdma::Backend` then runs a **second** exchange round for the
[READ channel](#read-channel), from its own constructor, so both rounds
happen in the same phase on every node.

| Round | Payload |
|-------|---------|
| 1 (`UCContext` ctor) | 16-byte `UcHandshake` (above). |
| 2 (`ReadChannel` ctor) | 20-byte packed `ReadHandshake`: the 4-byte RC QPN for that peer, the 4-byte atomic rkey, the 8-byte atomic base address, the 4-byte atomic word count. |

!!! danger "The sizes are load-bearing"
    The rounds are told apart by their payload sizes alone.
    `discovery::exchange` drops any datagram whose payload length is not the
    one this round expects. The size difference is what stops a straggling
    round-1 reply from being parsed as round-2 data. The three sizes are
    declared once in `base_context.h` (`UD_QPN_ROUND_BYTES`,
    `UC_HANDSHAKE_BYTES`, `READ_HANDSHAKE_BYTES`) with a `static_assert` that
    they differ. Each round's struct asserts its own size against its constant
    where it is defined; a future field that makes two rounds the same size
    fails the build.

### READ channel

[`ReadChannel`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/read_channel.h)
holds one small **RC** queue pair per remote (a send queue of 16, one receive
entry). The pairs share the context's protection domain, memory regions and
completion queues: a passive read lands in the landing area, with its local
key. RC is required because READ and the atomics are the verbs the UC and UD pairs cannot carry: the responder has to send data back. It is the transport behind
`RemoteMemory::read` and behind the pull-style failure
detectors (`examples/fd.cpp`, `--plane read`). Each pair is connected with
`max_rd_atomic = max_dest_rd_atomic = BaseContext::ATOMIC_SLOTS_PER_TARGET`
(4, the landing ring's slots per target). The device bounds each side
(`RCQueuePair::one_sided_depths`): `max_qp_rd_atom` bounds the responder
(`max_dest_rd_atomic`), `max_qp_init_rd_atom` the requester
(`max_rd_atomic`). A device that bounds lower is said at DEBUG. A batch's four
posts to one peer are thus in flight together instead of being serialised by
the NIC.
`RdmaSendDrain.FourOneSidedReadsToOnePeerCompleteTogether` and the
`atomics, four in flight [rdma]` cell pin it.

The constructor takes the `BaseContext` itself, because round 2 advertises
the context's [atomic word plane](#atomic-word-plane) as well as the QPNs. It
runs five named steps:

- `peer_retry_policy_for`: the retry policy of the per-peer pairs, by the device.
- `create_peer_pairs`: one RC pair per remote, put in INIT.
- `create_loopback_pair`: the self pair, when the device has atomics.
- `advertised_words`: the plane's words, or zero.
- `exchange_handshakes`: the round, every pair connected on its peer's reply.

Its queue pairs and per-peer handshake records are indexed by the peer's
[dense cluster position](#peer-tables-are-indexed-by-position), checked by
`peer_position()`. `remote_atomic_info(target, word)` returns the
`{rkey, address}` pair a one-sided operation needs for a peer's word;
`remote_atomic_words(target)` returns how many words that peer advertised.

The channel also owns the **loopback self queue pair**: one extra RC pair
connected to *itself* via `RCQueuePair::connect_raw`, with the local port's
own LID, own GID and own QPN. There is no `RemoteSystem` to read a destination
out of, which is why `connect` has a raw variant. It exists so a node can run
one-sided operations against its own atomic words with the same post,
completion and drain path it uses for a peer. The local replica of a
one-sided quorum protocol thus needs no special case. It is built only when
`context.atomic_capable()`, since there is nothing for it to carry otherwise,
and it is never advertised, since no peer addresses it.

`post_read_word` / `post_cas_word` / `post_write_word` take the target as a
`net::Position`. The cluster's own position routes to the self pair with the
local rkey and base address (`atomic_pair_for`, `atomic_target_of`); a self
target without a self pair is `ConfigError` (`plane-unsupported`).

!!! warning "The self pair is patient; the per-remote pairs are not, on hardware"
    `connect_raw` takes the RTS requester knobs (`timeout`, `retry_cnt`,
    `rnr_retry`) and defaults them to `RCQueuePair::FAILFAST_*`
    (`timeout = 8`, about 1 ms per attempt, one retry). `connect` takes them
    as a `RetryPolicy` (`FAIL_FAST`, `PATIENT`, `SOFTWARE_PEER`), `FAIL_FAST`
    by default. That is right for a pair pointing at a **peer** on a hardware
    device: the caller blocks on each completion and the failure model is
    crash-stop. A monitor frozen in a retry storm of about half a second
    stops its own heartbeats and gets falsely suspected in cascade. On a
    **software** device (soft-RoCE, soft-iWARP: `nic::is_software_rdma_device`
    over the device's name) the per-peer pairs run `SOFTWARE_PEER`
    (`RCQueuePair::retry_policy_for`, the read channel's choice, said at
    INFO). Its attempt is the patient one of about 67 ms, since soft-RoCE's
    responder stalls for milliseconds after a heavy load, which the fail-fast
    budget reads as a dead peer. Its retry count is **finite**
    (`SOFTWARE_PEER_RETRY_COUNT`, six: seven attempts), because soft-RoCE
    retries forever on the count 7 (`INFINITE_RETRIES`) and a peer over it
    would never be found dead. Failure detection over a software device is
    slower for it, within half a second.

    The **loopback** pair connects with `RCQueuePair::PATIENT_*`
    (`timeout = 14`, about 67 ms per attempt, `retry_cnt = 7`,
    `rnr_retry = 7`) instead. On a hardware device `retry_cnt = 7` is a
    literal count: seven transport retries, the InfiniBand maximum, so the
    pair errors out after about half a second rather than never. Only
    `rnr_retry = 7` is the infinite-retry sentinel of the specification, and
    it is inert on this channel either way. RNR NAKs need a missing receive
    WQE, and READ, ATOMIC and WRITE consume none. `MIN_RNR_TIMER_CODE`, the
    responder's 0.64 ms, is set for a well-formed RTR and nothing else. The
    pair's destination is this node: a timeout there means a transient local
    stall, not a dead peer. Its consequence would be permanent, because an RC
    queue pair that exhausts its retries goes to ERROR and nothing resets it.
    The node would lose access to its own replica for the rest of the run.
    Trading latency for survival is the right side of that asymmetry.

### Atomic word plane

RDMA atomics require the target address to be naturally 8-byte aligned, which
the arena's slot stride cannot guarantee. `BaseContext` therefore registers a
**second** memory region holding a `std::uint64_t` array:

| Range | Purpose |
|-------|---------|
| `[0, ATOMIC_DATA_WORDS)` (128) | The words peers address remotely: `atomic_word(w)` locally, `atomic_base() + w * 8` remotely. The last (`PROBE_WORD`) is the byte-order probe's; a register gets one of the other `REGISTER_WORDS` (127). |
| `[ATOMIC_DATA_WORDS, + ATOMIC_SCRATCH_WORDS)` (256) | Per-operation landing words for results, `scratch_word(slot)`, grouped into one [ring](#landing-rings) of 4 per target. |

Landing words are needed because a one-sided read or CAS cannot deposit its
result into an arbitrary local variable: the destination must sit inside a
registered region. The region is 384 words (3 KB) and is **node-local**. Only
its `[0, ATOMIC_DATA_WORDS)` prefix is ever addressed remotely, and the
handshake advertises exactly that count, so widening the landing area changes
nothing on the wire.

#### Landing rings

`LandingRing`
([`context/landing_ring.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/context/landing_ring.h))
owns the landing words as `ATOMIC_TARGETS` (**64**) rings of
`ATOMIC_SLOTS_PER_TARGET` (**4**) slots. Those are 63 peers keyed by their
[dense cluster position](#peer-tables-are-indexed-by-position), plus this node
itself at `SELF_TARGET` (63) for loopback operations. The **global slot id** a
caller sees is `target * 4 + i`.

| Call | Meaning |
|---|---|
| `acquire(target, kind)` | Take a free slot from that target's ring and return a `Ticket{slot, generation}`. Throws `LogicError` (`out-of-range`) for a target without a ring, `LogicError` (`landing-ring-exhausted`) when all four are in flight. |
| `inspect(slot, generation)` | Identify a completion without freeing the slot: `live` is false for a straggler, a duplicate, or an out-of-range slot. |
| `release(reaped)` / `release(slot, generation)` | Free a slot and bump its generation (never to 0). The ticket form is for a post that threw. |
| `complete(slot, generation)` | `inspect` plus `release`: what a reaper that need not read the landing word uses. |

The generation is the load-bearing part. A slot is reused, so an index alone
cannot say *which* operation a completion belongs to. Reading a straggler's
word as the current operation's result is a silent correctness failure, not a
miscount: a stale READ completion marking a CAS "done" that never ran. With
the generation, a completion nobody is waiting for is recognised and dropped
by whichever drain dequeues it. That is what lets a quorum phase **return at
its k-th success and leave the rest in flight**. It is also why there is no
drain-to-empty, no abandon path and no poisoning anywhere in the one-sided
plane.

Ring exhaustion is per target and self-healing. Four abandoned operations
towards *one* target must pile up before a fifth post to it throws, and each
frees itself as its completion is dequeued. Every other target keeps working
throughout, which is why the exhaustion has **its own code** (`LogicError`,
`landing-ring-exhausted`). A quorum driver catches `LogicError`, checks the
code, skips that one
replica for the round, and carries on. Every other throw out of a post (no
atomics, a word outside the peer's plane, a failed `ibv_post_send`) means the
operation was never viable. A post that throws releases its slot first, so a
rejected operation never burns one.

The ring is pure bookkeeping, with no verbs and no device, and is exercised
directly by
[`tests/unit/backends/landing_ring_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/unit/backends/landing_ring_test.cpp).

The region registers with `IBV_ACCESS_REMOTE_ATOMIC`, but that registration
is **not** the capability check:

```cpp
m_atomic_capable = flagged_mr_ok && m_interface.is_rdma_atomic_supported();  // flagged_mr_ok: the region registered with IBV_ACCESS_REMOTE_ATOMIC
```

!!! warning "`ibv_reg_mr` does not validate atomic support"
    The kernel's `ib_check_mr_access()` never consults the device's
    `atomic_cap`, so `IBV_ACCESS_REMOTE_ATOMIC` registers successfully even
    on an `IBV_ATOMIC_NONE` device. A node that trusted the registration
    would advertise a full word plane and then have its RC queue pair torn
    down by the first incoming CAS. The authority is the device probe,
    [`NetworkInterface::is_rdma_atomic_supported()`](nic.md#one-sided-atomic-capability),
    the `ibv_query_device().atomic_cap` reading taken during discovery. The
    plain read/write re-registration in the constructor is kept only for a
    registration that fails for some *other* reason (an access combination a
    provider rejects). It is not the non-atomic-device path.

`atomic_capable()` gates every atomic operation. A node for which it is false
advertises **`atomic_words = 0`** in round 2. Its rkey and base are valid and
unusable, so the count is the only signal a peer can act on.
`ReadChannel::remote_atomic_words(target)` is how the initiator side reads
it. `Backend::check_atomic` refuses a word at or past the advertised count
before any post (`LogicError`, `out-of-range`), and `remote_atomic_info`
asserts the same bound. A word index therefore never resolves into the peer's
scratch area.

A node whose [membership role](../programming-model/registers.md#membership-roles)
is `system::Role::CLIENT` advertises **0** the same way, however capable its
device: it hosts no replica, so no peer may post to its data words. Zero
already means "do not post here" on this wire, so the role costs no wire
change beyond the discovery record's role byte. The atomic region itself stays
allocated and registered on a client. It is node-local (3 KB), and the client
still *initiates* one-sided operations, which need its landing rings and
scratch words.

The responder side is armed from the same flag. `RCQueuePair::init` takes a
`remote_atomic` argument; the READ channel passes `context.atomic_capable()`
for every per-remote pair, and builds the self pair (with the flag on) only
when it is true. The advertisement and what the queue pairs accept therefore
never disagree.

#### The one-sided atomic surface

`backends::OneSided` declares the word plane's three blocking verbs beside
`words()`, and the RDMA backend implements them:

| Call | Verb | Notes |
|------|------|-------|
| `OneSided::words()` | none | `REGISTER_WORDS` (the plane minus the probe's word), or **0** when the device probe says no atomics. |
| `OneSided::read_word(peer, word)` | `IBV_WR_RDMA_READ` | Byte-transparent; the word arrives as it sits in the peer's memory. |
| `OneSided::write_word(peer, word, value)` | `IBV_WR_RDMA_WRITE` | Staged through the operation's own landing word: the source of a one-sided write must itself be in a registered region. |
| `OneSided::cas_word(peer, word, compare, swap)` | `IBV_WR_ATOMIC_CMP_AND_SWP` | Returns the value the responder found; `result == compare` means the swap happened. |

`OneSided::words()` is a local query. The other three **block**: they are the
posting path plus a wait for their own completion (`await_slot`), matched on
**landing slot** through the one drain (`drain_send_cq`, below). Ordinary
`SEND` / `RETX` completions found on the way get their usual bookkeeping. A
one-sided completion belonging to somebody else reaches the plane's
completion handler, or is freed as a straggler. A passive `READ` completes its
own `RemoteMemory::read`. A failed status on *their* operation throws
`EnvironmentError` (`peer-unreachable`, the message
`One-sided atomic failed (remote unreachable or dead)`); a straggler's failure
is not theirs to raise.

The **landing slot** identifies an operation in flight. Callers never compute
one: the `post_*_atomic` calls **return** the slot they acquired, and the
completion handler **reports** it back with each completion. Feed exactly that
value into `atomic_scratch(slot)`. A peer whose dense cluster position is
outside the landing plane is refused with a throw (`LogicError`,
`out-of-range`) rather than an `assert`. Sharing a ring would corrupt results
silently in a release build. `atomic_scratch(slot)` is bounded the same way.

##### Peer tables are indexed by position

**Every** per-peer table in the RDMA backend is subscripted by the peer's
**cluster position** (`net::Position`, self included, its slot unused):

- `ReadChannel`'s RC queue pairs and its record of each peer's advertised atomic plane (rkey, base, word count), and through `Backend::target_index` the landing rings above.
- `UCContext`'s queue pairs, remote rkeys and remote landing-area start addresses, plus the QPN → position map used to resolve a completion's sender.
- `UDContext`'s per-remote address handles and QPNs (`m_remote_info`).
- The per-peer payload slots of the `discovery::exchange` rounds that set all three up.

Each of these is sized `cluster.size()` and indexed by the peer's
[position](cluster.md#positions-the-one-per-remote-key)
(`RemoteSystem::position()`), self's slot unused.
`ReadChannel::peer_position` checks the position names a slot of the channel
(a queue pair exists behind it) and otherwise throws `LogicError`
(`unknown-position`, "RDMA read channel does not know this peer").

`rdma::Backend` implements the `backends::OneSided` capability
(`Backend::one_sided()` returns it): `supported`, `words`,
`remote_words(target)`, `post_read` / `post_cas` / `post_write(target, …)`
returning the landing slot, `landing_word(slot)` and
`set_completion_handler(handler)`. A target equal to the cluster's own
position reaches this node's words through the loopback self queue pair. That
is the interface the register engine's one-sided batches use: the engine
installs its handler once, at construction. Underneath, the concrete class
keeps its **non-blocking batch surface**: `atomic_supported()`,
`remote_atomic_words(peer)`, `post_read_atomic`, `post_cas_atomic`,
`post_write_atomic`, `post_read_atomic_self`, `post_cas_atomic_self`,
`post_write_atomic_self` and `atomic_scratch(slot)`. Each `post_*` returns
the **landing slot** its operation owns. A quorum protocol posts one operation
per replica, records the slots, and counts the completions the handler
reports until its quorum is in. It pays no round trip per replica in
sequence, and it need not wait for the stragglers.

The handler receives `Completion{slot, op, ok}`. The `op` is the kind the
ring recorded at post time, which is what a harvest keyed on the slot alone
would be missing (see the WRITE note below). A completion the ring no longer
recognises is freed and **not** reported: it belongs to nobody, which is
precisely the property that allows stopping at the quorum. The handler runs
*before* the slot is freed, so the landing word it reads cannot have been
handed to a new post in the meantime. It runs from whichever call dequeued the
completion, `poll` on the loop thread or a blocking convenience's own wait,
and must not throw. It may post, not wait: a blocking verb from inside it
throws `LogicError` (`nested-wait`).

A posted **WRITE** differs from the other two in what it leaves behind: it
lands no value in its landing word, only a completion. It *uses* that word
though. The source of a one-sided write must itself sit in a registered
region, and the write is not inline, so `post_write_atomic(_self)` stages the
value in the operation's **own** slot. Nothing else can overwrite that source,
since the slot is the operation's until its completion is reaped. Reading the
word back after the reap returns the value that was written, not a result
fetched from the target, which is why the completion reports its `op`.

`remote_atomic_words(peer)` is the **capability question to ask about a
peer**, and it is not the same statement as that peer's NIC flag
(`NetworkInterface::is_rdma_atomic_supported()`). The flag describes the
device. The advertised count describes what the peer's backend registered and
published in the READ-channel handshake, and it is what every post towards
that peer is bounded against. A peer whose atomic-flagged memory registration
fell back advertises 0 words with its flag still true. A protocol that picks a
plane at setup time must gate on the advertised count; the register engine's
one-sided gate does. Otherwise a node creates a register whose first operation
throws.

There is **no outstanding-batch guard**. The send completion queue has **one
drain** (`Backend::drain_send_cq`): one non-blocking pass that routes every
completion by its work-request type to its owner, whichever call ran it. Four
callers run it. `poll`, after the receive queue. `drain_before_post`, at the
head of a `send`, `broadcast`, `multicast` or `RemoteMemory::write`.
`RemoteMemory::read`, before its post and in its wait. The blocking verbs, in
their wait. `poll` runs it on every poll while a one-sided operation is
outstanding, since the plane's handler must get those completions promptly.
Otherwise it runs once after a post, in the first poll that delivers no frame:
what the queue holds then is reaped, the previous post's completion as a rule.
A send's completion no idle poll follows (a loop that blocks between events
blocks first) is reaped at a later post's head drain. That drain runs at the
post after `Backend::DRAIN_EVERY_POSTS` (32) posts without one. It runs at
once when fewer than that many SEND slots, or fewer than that many RECEIVE slots,
are free. The received frames a caller retains or re-sends hold the receive pool
until their RETX completion is reaped
(`RdmaSendDrain.ATransmitDrainsTheSendQueueOncePerBatchOfPostsNotEveryPost`,
`…WhenTheSendPoolRunsLow`, `…WhenTheReceivePoolRunsLow`). A latency-bound
program spinning through `poll` pays one send-queue poll per post, off the
critical path, and none per spin iteration. `Stats::send_drains` counts the
drains
(`RdmaSendDrain.AnIdlePollDrainsTheSendQueueOnceAfterAPostAndAOneSidedPostKeepsDraining`,
`…APollThatDeliversAFrameSkipsTheDrain`).

| Completion type | Owner |
|-----------------|-------|
| `SEND`, `RETX` | `complete_send_wc`. The status is read first: an error status counts in `Stats::send_errors` and marks the peer the pair names unreachable. Then the slot is released, or re-posted to its queue pair, when its last completion arrived (`complete_send`, the fan-out count). A post the device refused never completes: `transmit` drops the frame at once (`drop_unposted`, `Stats::send_drops`), and a broadcast's fan-out is armed with the posts the device accepted. |
| `ATOMIC_READ`, `ATOMIC_CAS`, `WRITE_1S` | `complete_one_sided_wc`: reaped through `reap_one_sided_wc`, which asks the ring whose operation it is. A live completion with an error status marks the ring's target (the peer's position) unreachable before anything else (`RemoteSystem::set_reachable(false)` through `Cluster::find_remote`, `Stats::unreachable_marks`), unless the target is this node. Not live (a straggler of a batch that returned): freed, reported to nobody. The slot a blocking verb awaits (`m_awaited_slot`): the verb's wait ends. Otherwise: the installed completion handler, then the slot is freed. |
| `READ` (passive) | `complete_passive_read_wc`: an error status first marks the RC pair's peer unreachable (`ReadChannel::position_of_qpn`). The `RemoteMemory::read` awaiting that local slot (`m_awaited_read`): its wait ends with the completion's status. None waiting: counted in `Stats::foreign_completions` and logged at debug (a caller's bug, not a lost loop). |

Blocking verbs and batch operations therefore coexist on the one send CQ. A
blocking `OneSided::read_word` that meets a batch's completion hands it to the
handler and keeps waiting for its own slot. A `RemoteMemory::read` that meets
one does the same. A batch that ended while its last post was in flight costs
nothing. `tests/privileged/backends/rdma_send_drain_test.cpp` pins the three
owners on the VM.

The same holds **across batches** and across phases: a phase may return at its
quorum, and the operations it walked away from are recycled by whichever drain
dequeues them next. This is why the registers' one-sided driver
(`src/runtime/registers/engine.cpp`) matches completions against the slots
*its* batch recorded, and stops at the quorum-th success like the message
plane.

#### Atomic byte order

InfiniBand carries atomic operands in big-endian. Some providers hand them to
the verbs consumer verbatim, others in host order, while plain READ and WRITE
stay byte-transparent. That would make `OneSided::cas_word` disagree with
`OneSided::read_word` about a word's contents. The backend probes at
construction, once the READ channel is up and the device reports atomics
(`probe_atomic_byte_order`). It writes a known value into the plane's last
word (`PROBE_WORD`, which no register gets) and posts a CAS against it through
the loopback self pair. It reads the operand order off the answer
(`rdma::atomic_byte_order`, `include/backends/rdma/atomic_order.h`). The value
itself means host order, its byte swap means wire order. Anything else is a
device the library does not understand, and the backend refuses to start
(`EnvironmentError`, `atomic-byte-order`) rather than run registers that
would disagree with reads. A swapped order is confirmed with a second CAS and
a byte-transparent READ under the shim. The decision (`m_atomic_order`) is
applied by `to_device` / `from_device` on every CAS operand and result, never
in `RCQueuePair`, which stays byte-agnostic. The probe leaves the word zero.
On rxe, mlx5 and mlx4 the answer is the identity, logged at debug.

### Address handles

Both transports build an `ibv_ah` describing how to reach a peer: UC in
`UCQueuePair::connect` at RTR, UD one per remote in the `UDContext`
constructor. Three `ah_attr` fields are easy to get subtly wrong:

- **`grh.sgid_index`**: the *local* port's GID-table index, from [`default_rdma_port().gid_index()`](nic.md#default-gid-selection). On a RoCE port this is what selects RoCEv2 over RoCEv1; hardcoding 0 pins the RoCEv1 link-local GID and makes RDMA non-routable. `connect` takes it as its `sgid_index` argument; both `UCContext` and `UDContext` pass `interface.default_rdma_port().gid_index()`.
- **`grh.hop_limit = 64`**: for RoCEv2 the GRH hop limit *is* the IPv4 TTL / IPv6 hop limit. A value of 1 is dropped at the first L3 hop; 64 is the conventional default and is harmless on a single-subnet IB/RoCE fabric.
- **`port_num`**: the *local* outbound HCA port, the one whose GID table `sgid_index` indexes into: `interface.default_rdma_port().port_index()`, **not** the remote's. They coincide on a homogeneous cluster but not on asymmetric or multi-port hosts, where pairing a local `sgid_index` with a remote `port_num` mis-selects the source GID.

The destination GID is the peer's advertised `default_gid()`, which after
[GID selection](nic.md#default-gid-selection) is the peer's chosen (RoCEv2)
GID.

### The multicast group

The **multicast group AH** (`MulticastChannel`,
[`multicast.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/multicast.cpp))
lives on the cluster interface's port, and only there: the port must be an
active *Ethernet* (RoCE) port, where `ibv_attach_mcast` needs no
subnet-manager join. The port is `default_rdma_port()`, the one the queue
pairs use, chosen by the port rule ([NIC features](nic.md)). Whether to build
the channel is a **cluster-wide decision** (`backends::rdma::decide_multicast`,
`multicast_decision.h`). The record of every node carries whether its port is
an active Ethernet port of a hardware device (the RDMA blob's flag). A
software device such as the VM's soft-RoCE has no hardware group and reads as
no such port, so a cluster over it takes the fan-out everywhere. Every node reads
every node's flag, and the group is built only if every flag says yes.
Otherwise every node runs the unicast fan-out and says so at INFO, naming the
nodes that lack the port (`unicast fan-out, decided cluster-wide: no active
Ethernet (RoCE) port on node3`). A device that refuses a group every node
agreed on is the one case left to the per-node fallback, logged as a WARNING.
`Options::rdma_multicast = OFF` forces the loop, and a cluster without remotes
builds no channel at all (`no peers`); `Backend::multicast_status()` says what
was decided. The unicast loop posts one work request per remote on one arena
slot and releases the slot on the last completion (`SendFanout`).

A multicast frame (the eight-byte frame header and the payload) carries at
most the port's active MTU less the 40-byte GRH
(`MulticastChannel::max_payload()`, from
`rdma::ud_payload_limit(rdma::active_mtu(context, port))` at construction).
A port whose reported MTU is outside the enum, a down port's 0, takes the
1024 fallback. That is 984 bytes on a 1024 port, so a 976-byte payload, and
4056 on a 4096 one; above it `post_send` throws naming the size and the limit
(`payload-too-large`). The same `active_mtu` caps the queue pairs'
`path_mtu`. The channel picks its own `sgid_index` from the port's GID table
(`multicast_sgid_index`). It takes the first *link-local* RoCE v2 entry, else the
first RoCE v2 entry, else index 0 (RoCE v1, the only entry mlx4 populates).
The sender of a multicast frame is its frame header's position, not the GRH's
source GID. The choice is not cosmetic. A RoCE v1 multicast frame is raw
Ethernet (ethertype 0x8915) that a multicast-snooping switch cannot classify
and may drop. A RoCE v2 frame is an IPv6/UDP packet it forwards like any
registered group. A snooping switch forwards a registered group to the ports
that reported a listener, so the channel also holds an **MLD membership** for
the group. That is a socket on the cluster interface joined to the IPv6
address of the group (`IPV6_JOIN_GROUP`), for the life of the channel. The
GID is that address, the destination of the RoCEv2 frames
(`MulticastChannel::group_address`). A
refused join is a WARNING at construction, not a failure
(`membership_held()`). The hop limit stays 1: the group is link-local scope
(`ff12::/16`) and must not leave the subnet. The destination LID is the
permissive one (`PERMISSIVE_LID`, all ones), ignored on RoCE.

The group is the cluster's own. Its GID is the prefix
`ff12:601b:636f:6d6d:7061:7373` and four bytes of FNV-1a (`utils/fnv.h`) over
the endpoints of the peer list in position order
(`MulticastChannel::group_gid`). Each endpoint feeds the hash as the four
bytes of its IPv4 address, then the two of its port, most significant first.
The GID is the same on every node of the cluster; the `MulticastGroup` tests
pin a known cluster's bytes. The NIC derives the Ethernet multicast MAC from
those four bytes. Another commpass cluster on the same segment or HCA port
therefore sends to another group, and its frames never reach this one's queue
pair. The sender of a frame is its header's position, and a frame naming this
node is the group's loopback, dropped. The group's queue pair owns the top
half of the arena's receive pool (`MulticastChannel::receive_slots_of(geometry)`,
`first_receive_slot_of`). Every path that gives a slot back (a receive, a
re-send's completion, a broadcast with nobody to send to) asks
`Backend::receive_queue_of(slot, attached, first_group_slot)` which queue pair it
belongs to. An ack or echo of a group frame returns its slot to the group.

### Operations

| Operation         | What happens |
|-------------------|--------------|
| `create_packet`   | Acquires a SEND slot from the arena; the frame header zeroed. The `peer` overload ignores the position. |
| `transmit`        | `drain_before_post`, then `BaseContext::create_send_request(peer, wire, WorkRequestID{SEND or RETX, slot})` → `UCContext::post_send`. `wire` runs from the frame header to the end of the packet, and the id names the packet's slot. A group frame's wire starts after its GRH, so the slot is not looked up from the wire. A held receive slot is refused (`held-frame-sent`). No completion wait; a refused post drops the frame (`drop_unposted`). |
| `transmit_broadcast` | One post per peer on the one slot, the fan-out armed with the posts the device accepted. A slot no post took, or that has no peer to go to, goes back at once. |
| `Multicast::transmit` | One post to the group's address handle (`MulticastChannel::post_send`) when the cluster has a group, else `transmit_broadcast`. |
| `poll`            | The stashed completion if `arm_readiness` took one, then one `ibv_poll_cq` of `min(max, 32)` on `receive_cq`. For each completion, `dispatch_receive_completion` classifies the bytes (after the GRH on the group's pair) and asks the context for the sender and the packet (`BaseContext::received`). On UC the sender is the queue pair's peer, which must agree with the header. On the group it is the header's sender, and a frame naming this node is dropped as the loopback. It builds the frame through `frame_for` and delivers it to the sink, the slot re-posted unless the frame was taken. An errored receive completion is counted (`Stats::receive_errors`) and its slot re-posted. Then the one send-queue drain, on every poll while a one-sided operation is outstanding and once in the first poll after a post that delivers no frame. Returns the frames delivered plus the one-sided completions the drain reported to the handler. `readiness_fd` is the receive CQ's completion channel; `arm_readiness` / `acknowledge_readiness` are the channel's notify, event and acknowledgement; `idle_policy` is `SystemConfiguration::power_level`. |
| `RemoteMemory::write` | `require_peer`, a SEND-area check (`foreign-buffer`), `drain_before_post`, then `UCContext::post_write(peer, remote_address, remote_rkey, body, slot)` after looking up the peer's landing-area base and rkey via `remote_passive_info`. The body alone goes; the write's completion frees the SEND slot as a send's. |
| `RemoteMemory::read` | `ReadChannel::post_read` on the peer's RC queue pair, then the one drain until the completion of its ticket (`WorkRequestID{READ, local slot}`) arrives. Blocking, refused from inside a handler (`nested-wait`); the mirror of `RemoteMemory::write`. A failed read is `EnvironmentError` (`peer-unreachable`). |
| `RemoteMemory::buffer` | Returns slot `slot` of the arena's landing area (`BufferType::LANDING`). |
| `drain_send_cq`   | The one drain of the send completion queue (private). Run by `poll` while a one-sided operation is outstanding, or once in the first idle poll after a post. Run by `drain_before_post` once per 32 posts or when a pool runs low, and by the blocking waits. See the one-sided plane section above. |
| `offload()`       | Null: no XDP dispatcher. A kernel-side routine registered on RDMA throws `ConfigError` (`plane-unsupported`). |

### Why UC by default

`Backend::m_context` is a `UCContext`. UC supports RDMA WRITE (`post_write`),
required for `RemoteMemory::write`, and its frames carry no GRH, where every
UD datagram does. UD is kept as the connectionless alternative; today it is
not wired into `rdma::Backend` (dormant, kept for a registry that may make
the UD context selectable). What keeps it compiled, constructed and able to
carry a datagram is `tests/privileged/backends/ud_context_test.cpp`. Two
processes over Soft-RoCE, each with an RDMA backend and a `UDContext` of its
own, send one datagram from one to the other.

## Testing the data path

No unit test can prove that a frame crosses a backend; the privileged test
binary carries a harness that does
(`tests/privileged/backends/data_path_test.cpp`). Two processes, one
`Commpass` each, exchange one 512-byte pattern (64 words derived from a
counter), and the initiator checks every word of the echo. It runs UDP on
`lo` with two ports, and RDMA over the test interface's device (`rxe0` on the
VM). It runs AF_XDP over a veth pair whose far end the parent moves into the
child's network namespace, since one process owns one queue of one interface.
The hardware pins
are the matrix's `pingpong verify` cells (`udp`, `rdma`, and `window 64
[afxdp]` for the re-transmit ownership, which needs zero-copy). The
two-process smoke of `abd_ycsb` (`tools/two_proc_smoke.sh`) is the ctest test
`two_proc_smoke` under the same label.

## See also

- [The backends, step by step](backends-walkthrough.md): one frame out and one in through each backend.
- [Memory & buffers](memory.md): `BufferedArena` and `OwnedBuffer` / `ViewBuffer` underpinning every backend.
- [Network types](net.md): `Message`, `Packet`, `Socket`, headers, addresses.
- [NIC features](nic.md): ntuple filters, the RX queue count.
- [XDP architecture](xdp.md): dispatcher, sub-programs and `freplace`, including `SocketRedirect` for AF_XDP.
- [Concurrency model](concurrency.md): what is safe to call from where.
- [Programming model → Backends](../programming-model/backends.md): user-facing API and selection.
