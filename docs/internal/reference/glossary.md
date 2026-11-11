# Glossary

!!! info "Source of truth"
    The headers each entry names. An entry links to the page that explains
    its term, and the source-of-truth block of that page is the entry's too.
    `analysis/docs/test_vocabulary.py` pins that the glossary carries every
    word of the paper's vocabulary.

Short definitions of the terms that recur across the docs. Each entry links
to the page that explains its term. The entries are grouped by subject and
alphabetical inside each group. The index below lists every term in
alphabetical order, and each links to its group.

| Initial | Terms |
|---|---|
| A to B | [Action](#programming-model), [`async::this_thread`](#loop-timers-and-threads), [Backend](#backends-and-the-wire), [`BinarySerializable`](#backends-and-the-wire), [Boot-isolated core](#isolation-and-placement), [`BufferedArena`](#backends-and-the-wire) |
| C | [CGroup](#isolation-and-placement), [Client](#registers), [Cluster](#cluster-host-and-discovery), [Communication primitive](#programming-model), [`CompletionQueue`](#backends-and-the-wire), [Condition](#programming-model), [Configuration error](#errors) |
| D to F | [Discovery record](#cluster-host-and-discovery), [Dispatcher](#kernel-side-routines-and-xdp), [DSL](#kernel-side-routines-and-xdp), [eBPF map](#kernel-side-routines-and-xdp), [Environment error](#errors), [Error code](#errors), [Foreign](#backends-and-the-wire), [Frame](#backends-and-the-wire), [Frame header](#backends-and-the-wire) |
| G to L | [Gate](#registers), [Isolation level](#isolation-and-placement), [Kernel-side (routine)](#kernel-side-routines-and-xdp), [`KernelVersion` / `Kernel`](#cluster-host-and-discovery), [Landing ring](#backends-and-the-wire), [Logic error](#errors), [Loop](#loop-timers-and-threads) |
| M to P | [Member](#registers), [Message](#programming-model), [`NetworkInterface`](#cluster-host-and-discovery), [`offset_of(field)`](#kernel-side-routines-and-xdp), [`Packet<Storage>`](#backends-and-the-wire), [Peer](#cluster-host-and-discovery), [Placement](#isolation-and-placement), [Plane](#registers), [Policy](#loop-timers-and-threads), [Position](#cluster-host-and-discovery), [Power level](#isolation-and-placement), [Prologue](#isolation-and-placement) |
| Q to R | [Queue pair (RC / UC / UD)](#backends-and-the-wire), [Queue set](#backends-and-the-wire), [Quorum](#programming-model), [Reachable](#cluster-host-and-discovery), [Receive action](#kernel-side-routines-and-xdp), [Register](#registers), [RemoteSystem](#cluster-host-and-discovery), [Replica](#registers), [Round key](#programming-model), [Round-trip estimate](#registers), [Routine](#programming-model) |
| S | [Shield (the boot shield)](#isolation-and-placement), [Slot](#registers), [`Socket`](#backends-and-the-wire), [State](#programming-model), [Step](#loop-timers-and-threads), [Store (of compiled programs)](#kernel-side-routines-and-xdp), [Straggler](#backends-and-the-wire), [Sub-program](#kernel-side-routines-and-xdp), [System configuration](#isolation-and-placement) |
| T to X | [Tag](#programming-model), [Timer](#loop-timers-and-threads), [Timer handle](#loop-timers-and-threads), [Twin](#kernel-side-routines-and-xdp), [`TypeTag<T>`](#programming-model), [UMEM](#backends-and-the-wire), [Update](#programming-model), [Wait mode](#loop-timers-and-threads), [wid](#registers), [`WorkRequestID`](#backends-and-the-wire), [XDP](#kernel-side-routines-and-xdp), [`XdpSupport`](#kernel-side-routines-and-xdp) |

## The programming model {#programming-model}

**Action**
: The paper's word for any entry of the API a protocol is built from. Its
Table 1 has five categories: the communication primitives, the routines, the
timers, the register primitives and the system configuration. A registered
action fires on a network event, a matching frame, or on a time event. See
[Programming model](../programming-model/index.md).

**Communication primitive**
: `send(peer, message)`, `multicast(message)` and
`receive<P>(condition, update)`: the paper's first category. `send` and
`multicast` are calls on the [backend](../programming-model/backends.md);
`receive` registers a condition and an update over a payload type.
`multicast` is one transmission the network fans out: a broadcast or a group
on UDP, a broadcast on AF_XDP, a hardware group on RoCE, else a unicast loop.
See [Communication primitives and routines](../programming-model/communication.md).

**Condition**
: The predicate that decides whether a registration runs on a frame (the
paper's "guard"). In user space it is a typed C++ lambda. In a kernel-side
routine it is a `meta::Condition` written in the
[DSL](../programming-model/dsl.md).

**Message**
: What a communication primitive carries between peers, the paper's word:
`send(peer, message)`. Under the backend it travels as a *Frame*: its bytes
behind the transport headers and the frame header. `net::Frame<>::get<T>()`
is the typed view of a received payload. See
[Network types](../internals/net.md).

**Quorum**
: A routine that runs its update once per round, on the matching frame from
the k-th distinct sender. A round key read from the payload
selects the round; without a key there is one round per registration. It
exists in user space ([`quorum`](../api.md#quorum)) and kernel-side
([`quorum_kernel`](../api.md#quorum_kernel)).

**Round key**
: The value a keyed `quorum` reads from a payload to select the tally a vote
joins: an op number, a view. In user space it is a callable,
`std::uint64_t(const Payload &)`; in the kernel it is an expression over the
payload. Keys increase: a greater key claims an entry of the round table, and
a smaller key is a late vote. See
[Communication primitives and routines → `quorum`](../programming-model/communication.md#quorum).

**Routine**
: The paper's word for `ack` and `quorum`, and their kernel-side forms:
registrations that capture a recurring pattern beyond the communication
primitives. `ack` replies to the sender, and `quorum` runs its update once
per round. In the code `actions::Routine` is also the base of `receive`, and
one `RoutineTable` keyed by the payload tag dispatches all three. See
[Communication primitives and routines](../programming-model/communication.md).

**State**
: A standard-layout struct deriving from `commpass::State`, created with
[`create_state<T>`](../api.md#create_state). It is plain memory until a
kernel-side routine names its members. From then its bytes are an eBPF map
that user space and the XDP programs share. See
[Shared state](../programming-model/state.md).

**Tag**
: The 16-bit name of a payload type on the wire: the FNV-1a hash of the type's
name, `meta::tag_of<T>()` in `include/meta/payload_tag.h`. `send<T>`
writes it into the frame header, and the routine table is keyed by it. A
specialisation of `meta::payload_tag<T>` pins one by hand. See
[Network types → Frame header](../internals/net.md#frame-header).

**`TypeTag<T>`**
: `utils::TypeTag<T>` (`include/utils/types.h`), an empty struct that carries
a type as a value. The routine table passes one to the constructor of a
routine to name its payload type.

**Update**
: The mutation applied when a condition holds (the paper's "reaction"). In
user space it is a typed C++ lambda. In a kernel-side routine it is one or
more `meta::Update` bundled into a `meta::Updates`. See
[DSL](../programming-model/dsl.md).

## Registers {#registers}

**Client**
: A node with `system::Role::CLIENT`, the paper's word: it issues register
operations, hosts no slot and counts in no quorum. See
[Registers → Membership roles](../programming-model/registers.md#membership-roles).

**Gate**
: A check that must hold before the library goes on. The one-sided plane of a
register has five, checked in order at creation. They are an 8-byte value, a
backend with the plane, atomics on the local device, a word left locally, and
a word left on the plane every replica advertised. `Plane::AUTO` takes the
message plane at the first that fails. An explicit `ONE_SIDED` throws there:
`ConfigError` (`plane-unsupported`) when the instance lacks the plane, and
`ConfigError` (`register-config`) otherwise. The length gate of the routine table and the membership gate of a
kernel-side program are two others. See
[Registers → The two planes](../programming-model/registers.md#the-two-planes).

**Member**
: A node with `system::Role::MEMBER`, the role of a replica: it hosts a slot
of every register, serves, and counts in quorums. See *Replica* and
[Registers → Membership roles](../programming-model/registers.md#membership-roles).

**Plane**
: The path a register operation takes to a replica, `registers::Plane`. On
the `MESSAGE` plane it is a request and a reply through the loop of the
replica, on every backend. On the `ONE_SIDED` plane the NIC of the replica
serves it alone, over RDMA, through `backends::OneSided`. `AUTO`, the
default, takes the one-sided plane when its gates hold. The paper says
"message plane", "one-sided plane" and "one-sided transport"; the record
lines say `mode=message` or `mode=onesided`. See
[Registers](../programming-model/registers.md).

**Register**
: A named, replicated raw register, the paper's shared-memory model: one slot
per replica. The register primitives `read`, `write` and `cas` each act on
one named replica; `batch` queues them and `await(k)` releases them. The code
is the `registers::` namespace, and its record lines are `DSM-RESULT`,
`DSM-READY` and `DSM-PEERS`. See [Registers](../programming-model/registers.md).

**Replica**
: A node that hosts a slot of a register: a `Commpass` instance with
`system::Role::MEMBER`. The paper says "replica" for the node and "slot" for
the copy it hosts. An operation names the replica it acts on, and the
replicas promise no consistency among themselves. See
[Registers](../programming-model/registers.md).

**Round-trip estimate**
: The smoothed round trip and its variance that the message plane keeps per
replica (Jacobson's estimator, fed by Karn's rule). The retransmit interval
of a batch is computed from it between `retransmit_floor` and `retransmit`,
and doubles at every retransmission up to `retransmit`. A replica silent for
`give_up_after` such ceilings is given up. See
[Registers](../programming-model/registers.md).

**Slot**
: The copy of a register that a replica hosts, the paper's word: one `T` per
replica. An operation acts on one slot by naming its replica. See
[Registers](../programming-model/registers.md).

**wid**
: The writer id of an ABD tag: the position of the node, defined on every
node whatever its role (`Register::wid()`). `registers::Tag` gives it 16
bits. `CasWord`, the one-sided word of the ABD example in
`examples/protocols/abd_shared.h`, gives it 5 bits, so a one-sided ABD
cluster has at most 32 members. See
[Registers](../programming-model/registers.md).

## Backends and the wire {#backends-and-the-wire}

**Backend**
: UDP, AF_XDP or RDMA: what carries the frames of a protocol (the paper's
word). Its kind is a `backends::Kind` (`Kind::UDP`, `Kind::AFXDP`,
`Kind::RDMA`), and the class that implements one is `backends::Backend`
(`Commpass::backend()`). Unless `Options::backend` names a kind, the registry
picks the first that every node supports: RDMA, AF_XDP, then UDP. "Transport"
is another word: the modes of a queue pair, or the headers under the frame
header. See [Backends](../programming-model/backends.md).

**`BinarySerializable`**
: `utils::BinarySerializable<N>`, the base of a type serialised to exactly N
bytes: its `serialized_size`, and the helpers `BinaryBuilder` and
`BinaryParser`. The wire format is network byte order. See
[Serialization](../internals/serialization.md).

**`BufferedArena`**
: `mem::BufferedArena`, one page-aligned block cut into a receive, a send and
a landing area of equal slots. Its geometry is a `mem::ArenaGeometry`
(`Options::arena`): by default 4096, 2048 and 16 slots of 1500 bytes. The UDP
and RDMA backends build their packets in it, with no allocation per packet.
See [Memory & buffers → BufferedArena](../internals/memory.md#bufferedarena).

**`CompletionQueue`**
: `rdma::CompletionQueue`, an owning wrapper of the driver's `ibv_cq`:
created on a device, polled in batches, destroyed with a failure logged. The
contexts hold one for receives and one for sends. See
[Backend implementations → Completion queue](../internals/backends.md#completion-queue).

**Foreign**
: Not this instance's own. A foreign datagram is bytes on the data port that
are no frame of this cluster, or a frame whose sender is not its endpoint's
position. It is counted in `Stats::foreign` and never delivered. A foreign
completion (`Stats::foreign_completions`) is a passive READ's that no
`RemoteMemory::read` awaits. A foreign buffer is a packet this backend did
not create: sending it throws `LogicError` (`foreign-buffer`). See
[Network types → Frame header](../internals/net.md#frame-header).

**Frame**
: What a backend sends and receives: the transport headers it builds, the
frame header and the payload, in one buffer. `net::Packet<Storage>` is that
buffer with its `header_bytes`. `net::Frame<Storage>` is what a routine
gets: the [position](../internals/cluster.md#positions-the-one-per-remote-key)
of the sender and the packet. See [Network types](../internals/net.md).

**Frame header**
: `net::FrameHeader`, the eight bytes in front of every payload on every
backend. They hold the magic `0xC5`, the version, the payload type's
tag, the sender's position and the payload length.
`net::frame_header(packet)` reads it. See
[Network types → Frame header](../internals/net.md#frame-header).

**Landing ring**
: `rdma::LandingRing`, the bookkeeping of the landing words on the node that
issues a one-sided operation. A READ or a CAS lands its result in a landing
word, and each target has a ring of four. A generation in the work request id
tells a live completion from a straggler; a fifth unreaped operation towards
one target is refused (`landing-ring-exhausted`). See
[Backend implementations → Atomic word plane](../internals/backends.md#atomic-word-plane).

**`Packet<Storage>`**
: `net::Packet<Storage>`, a buffer read as headers followed by a body, with
the length of the headers in `header_bytes`. `get_body<T>()` and
`get_header<H, HT>()` reach the two by offset. See
[Network types → Packet](../internals/net.md#packet).

**Queue pair (RC / UC / UD)**
: An RDMA send and receive endpoint. UC (unreliable connected) is the
two-sided data path, one pair per peer. RC (reliable connected) carries the
one-sided READ and the atomics. UD (unreliable datagram) needs no connection
and reaches the multicast group. See
[Backend implementations → Queue pairs](../internals/backends.md#queue-pairs).

**Queue set**
: `afxdp::QueueSet`, the NIC RX queues an AF_XDP instance binds one socket
each to. `resolve_queue_set` resolves it from `SystemConfiguration::queues`:
by default queue 0, steered, on a NIC that takes ntuple rules, and every
queue on one that does not. The set travels in the AF_XDP blob of the
discovery record, and two instances on one host need steered, disjoint sets.
See [Backend implementations → The queue set](../internals/backends.md#queue-set).

**`Socket`**
: `net::Socket`, an RAII wrapper of a socket descriptor: `bind`,
`bind_to_device` (by interface index), `set_broadcast`, the multicast and
buffer options. A copy duplicates the descriptor and the destructor closes
it. See [Network types → Socket](../internals/net.md#socket).

**Straggler**
: What is late for the round it belongs to. A bootstrap straggler is a late
discovery hello or an exchange retransmit that reaches the data port. The peer
that sends it, still in the bootstrap, is called a straggler too. The datagram
is counted in `Stats::stragglers` and never delivered, and the UDP backend
answers a late hello with this node's record. A one-sided straggler is a
completion whose generation its landing word no longer holds, because the
batch returned at its quorum: the backend frees it unreported. See
[Network types → Frame header](../internals/net.md#frame-header) and *Landing
ring*.

**UMEM**
: `afxdp::Umem`, the memory region the AF_XDP sockets share with the kernel:
one page-aligned buffer cut into frames of equal size, with a fill ring and a
completion ring. See
[Backend implementations → UMEM](../internals/backends.md#umem).

**`WorkRequestID`**
: `rdma::WorkRequestID`, the 64-bit `wr_id` of an RDMA work request, packed:
the kind, the slot it concerns and, for the one-sided kinds, the generation of
the landing slot. The kinds are `SEND`, `RECEIVE`, `RETX`, `READ`,
`ATOMIC_READ`, `ATOMIC_CAS` and `WRITE_1S`. See
[Backend implementations → Work request IDs](../internals/backends.md#work-request-ids).

## Kernel-side routines and XDP {#kernel-side-routines-and-xdp}

**Dispatcher**
: `xdp::Dispatcher`, the one XDP program an interface takes, compiled at build
time from `src/xdp/dispatcher.c` and embedded. A sub-program replaces one of
its 16 slot functions (`MAX_PROGRAMS`) through `freplace`. Its `used` word
(`used_word()`) says which slots the chain calls. See
[XDP architecture](../internals/xdp.md).

**DSL**
: The format-string language of the kernel-side conditions and updates:
`meta::Condition`, `meta::Update`, `meta::Updates`. The verdict of a routine
is a `meta::ReceiveAction`, and a state it names derives from
`commpass::State` (`include/meta/state.h`). See
[Condition / Update DSL](../programming-model/dsl.md).

**eBPF map**
: Kernel-side storage that an eBPF program reads and writes. `xdp::StateMap`
is the one behind a `State`, created when the first kernel-side routine names
the type of the state. See [Shared state](../programming-model/state.md).

**Kernel-side (routine)**
: A registration whose condition and updates run in the XDP program, not in
`run()`: `receive_kernel`, `ack_kernel`, `quorum_kernel`, `timeout_kernel`.
The paper does not present them. See
[Kernel-side routines](../programming-model/kernel-actions.md).

**`offset_of(field)`**
: `utils::offset_of`, the byte offset of a member given by member pointer,
measured on a default-constructed object. The DSL uses it to place the fields
an expression names. See [DSL](../programming-model/dsl.md).

**Receive action**
: `meta::ReceiveAction`, the verdict of a kernel-side routine on a packet
once its updates ran: `PASS`, `DROP` or `RETX`. See
[Kernel-side routines → Receive action](../programming-model/kernel-actions.md#receive-action).

**Store (of compiled programs)**
: The directory where `xdp::Compiler` keeps the BPF object of every
kernel-side routine it compiled, as `<key>.o`. The key is a fingerprint of the
generated source and the compile flags. A program found in the store needs no
clang. `COMMPASS_XDP_CACHE` names the directory; the default is
`commpass/xdp` under the user's cache directory. See
[XDP code generation → Compiler](../internals/xdp-codegen.md#compiler).

**Sub-program**
: An XDP program attached into one of the dispatcher's slots through
`freplace`: `xdp::Receive`, `xdp::Quorum`, `xdp::Timeout`,
`xdp::SocketRedirect`. See [XDP architecture](../internals/xdp.md).

**Twin**
: The same routine on the other side of the kernel boundary. The user-space
twin of a kernel-side routine is the registration that runs in `run()`:
`receive` for `receive_kernel`, `ack` for `ack_kernel`, `quorum` for
`quorum_kernel`, `timeout` for `timeout_kernel`. It needs no compiler, so a
kernel-side routine refused on a node without clang (`compiler-missing`)
names it. See [Kernel-side routines](../programming-model/kernel-actions.md).

**XDP**
: eXpress Data Path: the hook in the Linux kernel where an eBPF program sees
a packet as soon as the NIC driver hands it over. The
[kernel-side routines](../programming-model/kernel-actions.md) run there.

**`XdpSupport`**
: `system::XdpSupport`, one of `NONE`, `SKB`, `DRV` and `HW`: the best XDP
attach mode an interface takes. `xdp::probe_support` probes it once, when a
decision first needs it, and the discovery record carries it. See
[NIC features → XDP support modes](../internals/nic.md#xdp-support-modes).

## The loop, timers and threads {#loop-timers-and-threads}

**`async::this_thread`**
: `assign_cores(cores)` and `get_cores()` for the calling thread, in
`include/runtime/async/thread.h`: what a program that places its own thread
calls. A set or a query the kernel refuses throws `EnvironmentError` (`isolation`). There is no
thread class: the timers run on the loop thread. See
[CPU & isolation → The thread functions](../internals/isolation.md#thread-functions).

**Loop**
: `runtime::Loop`, one per instance: it owns the routine table, the timers,
the posted work and a wake descriptor. The thread inside `run()` runs it, or
`step()` drives it one iteration at a time. `stop()`, `post()` and the handle
methods may be called from any thread; everything else runs on the loop
thread. See [Timers → The loop](../programming-model/timers.md#the-loop).

**Policy**
: `async::Policy`, the wait strategy of a timer, with the paper's four names:
`HIGH_THROUGHPUT`, `BALANCED`, `LOW_POWER` and `AUTO`. `AUTO` is resolved from
the interval at registration (`async::resolve`). See
[Timers → Policy](../programming-model/timers.md#policy).

**Step**
: `Loop::step(timeout)`, reached through [`Commpass::step`](../api.md#step):
one iteration of the loop. It runs the posted tasks and the due timers and
polls up to eight frames. When nothing happened it waits until the nearest
deadline, `timeout` or an event. It returns whether anything happened. A
program that drives its own loop calls it instead of `run()`.

**Timer**
: A `cron` (periodic) or a `timeout` (one-shot, re-armed through its handle)
with a wait policy: the paper's second category. It is an entry of the
instance's loop, run on the loop thread and named by an `async::TimerHandle`.
See [Timers](../programming-model/timers.md).

**Timer handle**
: `async::TimerHandle`, what `cron` and `timeout` return by value: `arm`,
`reset`, `stop`, `armed`, `elapsed`. It is usable from any thread: off the
loop thread, the three mutating methods post themselves to the loop. A
default-constructed handle names no timer, and every operation on it throws
(`stale-timer-handle`). See
[Timers → The handle](../programming-model/timers.md#the-handle).

**Wait mode**
: How an idle iteration waits, `runtime::WaitMode`: `SPIN`, `BALANCED` or
`BLOCK`. It follows the most demanding of the armed timers, the backend's
idle policy and the power level. A `BALANCED` backend (UDP) gets a
**grace**: after an event the loop keeps polling for `Options::balanced_grace`
before it blocks, 200 µs by default (`Loop::DEFAULT_GRACE`). See
[Timers → The loop's wait mode](../programming-model/timers.md#wait-mode).

## System configuration: isolation and placement {#isolation-and-placement}

**Boot-isolated core**
: A core listed in `/sys/devices/system/cpu/isolated`, reserved at boot with
`isolcpus=` (the boot shield play sets it). Under `kernel_isolated_cores`
`IGNORE`, the default, commpass never takes one. Under `PREFER` or `REQUIRE`
the automatic choice takes one first. See
[CPU & isolation → Kernel-isolated cores](../internals/isolation.md#kernel-isolated-cores).

**CGroup**
: `system::CGroup`, a cpuset cgroup through `libcgroup`, opened or created.
Its destructor writes back the core set the cgroup had when opened, and
deletes a cgroup it created. See
[CPU & isolation → CGroup wrapper](../internals/isolation.md#cgroup-wrapper).

**Isolation level**
: `SystemConfiguration::isolation_level`, the paper's option: whether `run()`
gives the instance its cores, and what it moves off them. `NONE` touches
nothing and `BALANCED` moves `user.slice`. `HIGH_PERFORMANCE` also moves every
sibling cgroup of the root and the other interrupts of the data NIC, and
needs four cores. See [CPU & isolation](../internals/isolation.md#isolationlevel).

**Placement**
: `system::Placement`, where an instance's loop runs: a member of the
instance, constructed in the prologue of `run()` from the configuration in
force. With a level other than `NONE` it takes the process's one isolation
hold and owns the `commpass` cgroup. It settles the cores (the explicit
set, or the choice by topology) and pins the loop's thread to the first. See
[CPU & isolation → Placement](../internals/isolation.md#placement).

**Power level**
: `SystemConfiguration::power_level`, an `async::Policy`: the floor under an
idle loop's wait on every backend. `AUTO` sets none. `HIGH_THROUGHPUT` floors
it at a spin and holds the power state of the cores, `BALANCED` at the grace.
`LOW_POWER` raises nothing, and lowers only the RDMA backend's own wait. See
[System configuration](../programming-model/system-configuration.md).

**Prologue**
: What `run()` does once per instance before the loop, to apply the
configuration in force. It constructs and applies the placement, places the
interrupts, and holds the power state of the cores under `HIGH_THROUGHPUT`. The
loop then takes the power level as its wait floor. A prologue that throws
undoes what it applied, and `step()` never runs one. See
[API → `run`](../api.md#run).

**Shield (the boot shield)**
: The kernel's boot line that keeps kernel work off a core range:
`isolcpus=`, `nohz_full=`, `rcu_nocbs=`, `rcu_nocb_poll`. The play
`ansible/commpass/shield.yaml` (`just shield <preset> <cores>|stock`) writes
it and reboots when it changed. It then moves the workqueues off the range and
lifts the RT runtime cap. No isolation level can do this from inside a
process. See
[CPU & isolation](../internals/isolation.md#kernel-isolated-cores).

**System configuration**
: The paper's fifth category: what a program sets about the host and the
instance. In the code it is `system::SystemConfiguration`: the isolation
level, the kernel-isolated cores, the power level, the cores and the queues.
`Options::system` holds it for `init`, and `Commpass::config_options()`
replaces it between `init` and `run()`, the queues excepted. See
[System configuration](../programming-model/system-configuration.md).

## The cluster, the host and discovery {#cluster-host-and-discovery}

**Cluster**
: The local node and the discovered peers, as `system::Cluster` holds them.
See [Cluster & systems](../internals/cluster.md).

**Discovery record**
: `system::DiscoveryRecord`, the 85 bytes a node sends in the discovery
round. They carry its role, port, position, MAC, IP and XDP support, then one
capability blob per backend that has one. A receiver throws
`ConfigError` (`peer-list-mismatch`) for a sender whose position differs from
the one its own list gives. See
[Serialization → DiscoveryRecord](../internals/serialization.md#discoveryrecord).

**`KernelVersion`** / **`Kernel`**
: `system::Kernel` reads the version of the running kernel from `uname`.
`system::KernelVersion` holds its three numbers and compares them. The XDP
and AF_XDP capabilities are probed through libbpf on `LocalSystem`, not read
from the version. See
[NIC features → Kernel introspection](../internals/nic.md#kernel-introspection).

**`NetworkInterface`**
: `system::NetworkInterface`, what the library knows of one NIC: its index,
MAC, IPs, RDMA ports, probed `XdpSupport`, ethtool features and MTU. See
[NIC features](../internals/nic.md).

**Peer**
: Another node of the cluster, the paper's word: `send(peer, message)`. The
code names a peer by its position (`net::Position`) and keeps what it knows
of it in a `system::RemoteSystem`. See
[Cluster & systems](../internals/cluster.md).

**Position**
: `net::Position`, the index of a node in the peer list sorted by (IP, port),
self included. Every node computes the same number, so it keys every per-peer
table and names the sender in every frame. `Cluster::self()` is this node's
and `RemoteSystem::position()` a peer's. See
[Cluster → Positions](../internals/cluster.md#positions-the-one-per-remote-key).

**Reachable**
: The liveness of a peer as the library holds it: one flag per remote,
`cluster().remote(p).reachable()`, `true` until something names the peer
dead. The RDMA backend clears it on a completion in error, the register
engine for a replica silent past its bound, the application with
`set_reachable`. The engine sets its own mark back at the next frame of the
replica, and immediately fails any batch that needs an unreachable peer. See
[Cluster → reachable](../internals/cluster.md#reachable).

**RemoteSystem**
: `system::RemoteSystem`, what the local node holds about a peer, built from
the discovery record of that peer: its interface, role, port, position and
`reachable` flag. See [Cluster & systems](../internals/cluster.md).

## Errors {#errors}

**Configuration error**
: `commpass::ConfigError`: the caller asked for something this host or this
cluster cannot do, such as a peer list without an entry for this node. It
carries an error code. See [Exception map](../internals/exceptions.md).

**Environment error**
: `commpass::EnvironmentError`: the operating system or a device refused
something the library needs, such as a cpuset write, an XDP link or clang. It
carries an error code. See [Exception map](../internals/exceptions.md).

**Error code**
: `commpass::ErrorCode`, the stable identity of a failure, printable with
`to_string`. A test or a program matches on the code; the message is prose
and may change. See [Exception map](../internals/exceptions.md).

**Logic error**
: `commpass::LogicError`: a method was called where the programming model
forbids it, or a library invariant failed. It carries an error code. See
[Exception map](../internals/exceptions.md).
