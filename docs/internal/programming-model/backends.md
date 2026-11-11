# Backends

!!! info "Source of truth"
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h):
    `Kind`, `BackendOptions`, the `Backend` class and its four capability accessors.
    [`include/backends/registry.h`](https://github.com/swystems/commpass/blob/main/include/backends/registry.h)
    and [`src/backends/registry.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/registry.cpp):
    the `Entry` shape, the `Registry`, the choice and the order of the shipped backends.
    [`include/backends/{multicast,remote_memory,one_sided,offload}.h`](https://github.com/swystems/commpass/tree/main/include/backends):
    the four capability objects.
    [`include/backends/{udp,afxdp,rdma}/backend.h`](https://github.com/swystems/commpass/tree/main/include/backends)
    and `src/backends/*/backend.cpp`: the three concrete backends, each with its `registry_entry()`.
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp):
    `choose_backend`, the facade's accessors and what they throw.

A *backend* is the mechanism commpass uses to send and receive packets. The
library ships three network backends, `RDMA`, `AF_XDP` and `UDP`, in that
priority order, and a program may register more. The section
[Beyond OS bypass](#beyond-os-bypass) says what the word reaches for in the
longer term.

## The backend kind and the registry

```cpp
namespace commpass::backends {
struct Kind {                                     // a backend's identity: the 32-bit FNV-1a of its registered name
  std::uint32_t id;
  constexpr explicit Kind(std::string_view name) noexcept;   // Kind("IO_URING"): a kind the core never heard of
  static constexpr Kind from_id(std::uint32_t id) noexcept;  // an id read from the wire
  static const Kind UDP, AFXDP, RDMA;             // "UDP", "AF_XDP", "RDMA"
};
std::string to_string(Kind);  // the registered name, read from the process table; "kind#<8 hex digits>" for an unknown id

struct BackendContext {       // what a backend is built from; the facade fills it once per instance
  system::Cluster &cluster;
  system::NetworkInterface &interface;
  std::function<xdp::Dispatcher &()> dispatcher;  // the interface's one XDP program, attached on the first call
  BackendOptions options;                         // the per-backend knobs of Options
};

struct Entry {
  Kind kind;
  std::string_view name;                          // to_string(kind): what the logs and the records print
  bool one_process_per_host;                      // checked on the peer list at init; false for the shipped three
  bool (*supported)(const system::System &);      // this host, or the record of a remote
  bool (*addressable)(const system::System &local, std::span<const system::RemoteSystem> remotes);
  std::unique_ptr<Backend> (*make)(const BackendContext &);
  std::vector<std::uint8_t> (*capabilities)(const system::LocalSystem &, const BackendOptions &);  // the kind's blob; null: none
  void (*parse_capabilities)(system::RemoteSystem &, std::span<const std::uint8_t>);              // the blob read back; null: none
};

class Registry {
 public:
  void add(Entry);                                              // before the first init; LogicError (bad-argument) otherwise
  const Entry &entry(Kind) const;                               // ConfigError (unknown-backend) if none
  std::optional<Kind> find(std::string_view name) const noexcept;  // by the registered spelling ("AF_XDP")
  void seal() noexcept;                                         // Commpass::init seals the process table
  bool sealed() const noexcept;
  std::span<const Entry> entries() const noexcept;              // registration order, the priority order of choose
  bool supported(Kind, const system::System &) const;
  bool usable(Kind, const system::System &local, std::span<const system::RemoteSystem>) const;
  Kind choose(const system::System &local, std::span<const system::RemoteSystem>, std::optional<Kind> wanted) const;
  std::unique_ptr<Backend> make(Kind, const BackendContext &) const;
  std::vector<system::CapabilityHook> capability_hooks(const BackendOptions &) const;  // one per entry, for the record
  static Registry &builtin();                                   // the process table: RDMA, AF_XDP, UDP, then the program's
};
void register_builtin_backends(Registry &);                     // enters the shipped three, in that order
}
```

A backend is a class under `include/backends/<name>/` with a static
`registry_entry()` that returns its `Entry`. `register_builtin_backends`
enters the shipped three into the process table, `Registry::builtin()`, in
the order RDMA, AF_XDP, UDP. That order is the priority order: `choose`
returns the first kind every node supports and the cluster can address. The
library is a static archive, so the shipped backends are entered by this
explicit call, never by a static initialiser the linker could drop.

A backend the core does not ship is registered by the program before its
first `init`: `backends::Registry::builtin().add(my_backend::registry_entry())`.
It is then named like any other, `Options{.backend = Kind("IO_URING")}`, or
by the word on an example's command line. The core has no list to edit. The
kind is the hash of the name, the discovery record carries the id with the
kind's blob, and `to_string` reads the name back from the table.
`Commpass::init` seals the table: from then on the ids are on the wire, and
a later `add` is refused. The worked example is the io_uring backend under
`examples/backends/io_uring/`, built from the installed headers alone;
[adding a backend](../internals/adding-a-backend.md) walks the steps with it.

`add` refuses an entry that lacks its name, its `supported` probe, its
`addressable` rule or its factory, naming the missing part. It refuses a name
that does not hash to the entry's kind, and an id another entry already
holds, naming both. The two capability hooks may be null: a kind with
nothing to put in the record.

The entry's two probes answer two questions. "Does this node support the
kind" is `supported`, run over this host and over every remote's discovery
record, not a switch in `System`. "Can this cluster use it" is
`addressable`, run over the records once every node supports the kind. UDP
and RDMA address any cluster. AF_XDP refuses two records of one host unless
both carry a steered queue set and the sets are disjoint: one process per
queue set, on any port. The reason is said at WARNING; the registry's
refusal names the kind alone. What each `supported` probe reads:

- UDP: nothing. Every host has it.
- AF_XDP: the kernel loads XDP and EXT programs and offers the XSKMAP map
  type (the `libbpf` probes), and the interface takes an XDP program in SKB
  mode at least.
- RDMA: the cluster interface maps to an RDMA port of a verbs device.

For a remote, each fact is read from its discovery record.

The facade constructs through `make` with a `BackendContext`. The context
holds the cluster, the interface, a function that attaches the interface's
XDP dispatcher on its first call, and the `BackendOptions`. The options are
copied from `Options` and from the system configuration (the queues and the
power level). Each constructor takes what it needs of the context. UDP takes
the socket buffer, the multicast group, the queue and the dispatcher. AF_XDP
takes the dispatcher, the UMEM frame count and the queues it resolves into
its queue set. RDMA takes the multicast and wait options and the queue.
Every one takes the arena's geometry, `options.arena`.

The two capability hooks give a kind a blob in the discovery record and read
a peer's blob back. RDMA's blob carries its port, whether its device serves
atomics, whether the port is an active Ethernet port of a hardware device,
and the arena geometry's four numbers. AF_XDP's blob carries a flag (the
port is steered to one queue) and the queue mask. UDP has no blob. A blob of
the wrong size is refused by its parser with `ConfigError` (`peer-record`);
discovery leaves that peer pending, so a corrected record still lands.

## Available backends

=== "UDP"

    | Class    | `commpass::backends::udp::Backend` |
    |----------|--------------------------------|
    | Header   | [`include/backends/udp/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/udp/backend.h) |
    | Requires | Nothing: a `SOCK_DGRAM` socket bound to `Options::port` on the cluster interface. |
    | Kernel-side routines | Yes: `offload()` is the interface's XDP dispatcher. |
    | Remote memory (passive slots) | No: `remote_memory()` is null, and `Commpass::remote_memory()` throws `ConfigError` (`plane-unsupported`). |
    | One-sided plane | No: `one_sided()` is null. |
    | Multicast object | The joined group or the unicast loop (`backend().multicast()`). Null when the limited broadcast is the one transmission. |
    | Largest payload | The arena slot less the eight-byte frame header: 1492 bytes at the default `Options::arena.slot_bytes` of 1500. A slot above the interface MTU is refused at construction (`slot-exceeds-mtu`). Above the limit `create_packet` throws `ConfigError` (`payload-too-large`). |
    | Idle policy | `BALANCED`: the loop polls for its grace after an event, then blocks on the socket. |

    The fallback: every host has it, so `choose` never fails while it is
    registered. Use it for local testing on `lo` and as the baseline that
    always works.

=== "AF_XDP"

    | Class    | `commpass::backends::afxdp::Backend` |
    |----------|----------------------------------|
    | Header   | [`include/backends/afxdp/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/backend.h) |
    | Requires | A kernel that loads XDP and EXT programs and offers the XSKMAP map type, probed through `libbpf`. An interface that takes an XDP program in SKB mode at least. |
    | Kernel-side routines | Yes: `offload()` is the interface's XDP dispatcher, shared with the redirect program. |
    | Remote memory (passive slots) | No (null). |
    | One-sided plane | No (null). |
    | Multicast object | Null: the L2 broadcast frame is the one transmission. |
    | Largest payload | The interface MTU, or the 4096-byte UMEM frame less the Ethernet header if that is smaller, minus the IP, UDP and frame headers: 1464 bytes at an MTU of 1500. A slot above the MTU is refused at construction (`slot-exceeds-mtu`). Above the limit `create_packet` throws `ConfigError` (`payload-too-large`). |
    | Idle policy | `LOW_POWER`: the loop blocks on the socket's descriptor. |

    A user-space socket fed by an XDP redirect program: one socket per queue
    of the instance's queue set, over one UMEM. Most examples that exercise
    the kernel-side path pin it.

=== "RDMA"

    | Class    | `commpass::backends::rdma::Backend` |
    |----------|---------------------------------|
    | Header   | [`include/backends/rdma/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/backend.h) |
    | Requires | An RDMA port of a verbs device (`libibverbs`) that maps to the cluster interface. |
    | Kernel-side routines | No: `offload()` is null, so `is_kernel_action_supported()` is false and the `*_kernel` routines are refused (`plane-unsupported`). |
    | Remote memory (passive slots) | Yes: the `backends::RemoteMemory` object (`slots`, `buffer`, `write`, `read`). A one-sided write lands in a slot of the peer's landing area; a one-sided READ pulls one out over a per-peer RC queue pair. See [`examples/passive.cpp`](https://github.com/swystems/commpass/blob/main/examples/passive.cpp). |
    | One-sided atomics | Yes: `backends::OneSided` (`words`, `remote_words`, `read_word`, `write_word`, `cas_word` and the posts) over the [atomic word plane](../internals/backends.md#atomic-word-plane). `words()` is 0 on a device without atomics. See [`examples/atomic.cpp`](https://github.com/swystems/commpass/blob/main/examples/atomic.cpp). |
    | Multicast object | The hardware group when the cluster has one (`is_group()` true). Null otherwise: the unicast fan-out is then the one transmission. |
    | Largest payload | The arena slot less the eight-byte frame header: 1492 bytes at the default slot of 1500. Any slot size on unicast: the HCA segments at the path MTU. A group multicast is bounded by the port's active MTU less the 40-byte GRH and the frame header, 976 bytes on a 1024 port. The post throws `ConfigError` (`payload-too-large`) above it. |
    | Idle policy | `HIGH_THROUGHPUT` unless `SystemConfiguration::power_level` says otherwise: the receive spins. |

    The highest-priority backend. The packet path bypasses the kernel network
    stack entirely, so no XDP program sees its frames and the kernel-side
    routines are refused.

## Communication primitives

`Backend` exposes more than one send and receive pair. The optional parts are
objects a program asks for: `multicast()`, `remote_memory()`, `one_sided()`
and `offload()` each return a capability object or null. No method of
`Backend` throws "not supported". The facade's `remote_memory()` and
`one_sided()` throw `ConfigError` (`plane-unsupported`) instead, and so do its
`*_kernel` routines when `offload()` is null. The contracts are in
[`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h),
[`multicast.h`](https://github.com/swystems/commpass/blob/main/include/backends/multicast.h),
[`remote_memory.h`](https://github.com/swystems/commpass/blob/main/include/backends/remote_memory.h),
[`one_sided.h`](https://github.com/swystems/commpass/blob/main/include/backends/one_sided.h) and
[`offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/offload.h):

| Primitive                          | Direction | Copy?                | Notes                                                                                       |
|------------------------------------|-----------|----------------------|---------------------------------------------------------------------------------------------|
| `send(peer, packet)` / `send(peer, T &)` | tx  | one copy into the packet | Returns `bool`. `false` means the backend refused the frame now: the frame is dropped, its slot freed, the drop counted in `stats().send_drops`. Nothing unwinds the loop; the model is best-effort. `peer` is a `net::Position`, as every peer argument below. A send to this node itself, or to a position the cluster does not have, throws `LogicError` (`unknown-position`) before any slot is taken. A packet that did not come from this backend's `create_packet` throws `LogicError` (`foreign-buffer`). A frame a routine holds throws `LogicError` (`held-frame-sent`). Delivery differs per backend: see [Per-backend `send` semantics](#per-backend-send-semantics). |
| `broadcast(packet)`                | tx        | as `send`            | Every remote gets it. UDP and AF_XDP send one broadcast datagram or frame to this process's port, or one per peer when the peers' ports differ; RDMA posts one send per peer. `false` when any destination refused the frame now. |
| `multicast(packet)` / `multicast(T &)` | tx    | as `send`            | Returns `bool` as `send`. One transmission that the network replicates: through the multicast object when the backend has one, else `broadcast`. UDP: one datagram to the IP multicast group `Options::udp_multicast_group` names, joined on the cluster interface, or to the limited broadcast address without a group. When the peers' ports differ it takes the unicast loop over the peers instead: one datagram cannot reach two ports. AF_XDP: the broadcast frame to this process's port, or one frame per peer at its own port when the ports differ. RDMA: one post to the hardware UD group (at most one MTU, unreliable) when the cluster has one, else the unicast fan-out. Meant for small periodic messages (heartbeats, notifications). |
| `poll(max, sink)`                  | rx        | **no copy**          | Delivers up to `max` frames to a `backends::FrameSink` without blocking. Returns the count of events: the frames, and on RDMA the one-sided completions its drain handed to the plane's handler. The `net::Frame` the sink gets (the sender's position and the packet) references backend-owned memory, valid until the sink returns unless a routine takes it. With `readiness_fd()`, `arm_readiness()`, `acknowledge_readiness()` and `idle_policy()` this is the [receive contract](../internals/backends.md#receive-contract) the loop is built on. |
| `RemoteMemory::write(peer, slot, packet)` / `write(peer, slot, T &)` | tx (one-sided) | one copy into the packet | A one-sided write into slot `slot` of the peer's landing area; the peer's CPU is not involved and nothing notifies it. Through `remote_memory()`: RDMA, null on UDP and AF_XDP, where `Commpass::remote_memory()` throws `ConfigError` (`plane-unsupported`). |
| `RemoteMemory::read(peer, remote_slot, local_slot, length)` | rx (one-sided) | RDMA only | Pulls `length` bytes out of slot `remote_slot` of the peer's landing area into local slot `local_slot`. A one-sided READ over the read channel's RC pair; the peer's CPU is not involved. Blocking; the mirror of `write`. Throws `EnvironmentError` (`peer-unreachable`) when the read fails. |
| `RemoteMemory::buffer(slot)` / `slots()` | rx  | n/a (memory region)  | The `ViewBuffer` over slot `slot` of the local landing area, where a peer's `write` lands and this node's `read` pulls into; `slots()` is how many every node has. RDMA only. |
| `OneSided::words()` / `remote_words(peer)` | query | n/a               | How many 64-bit words of the [atomic word plane](../internals/backends.md#atomic-word-plane) this node and a peer offer. RDMA only; 0 on a device without atomics, and 0 for a `CLIENT`-role peer, which hosts no words. |
| `OneSided::read_word(peer, word)`  | rx (one-sided) | n/a             | Reads one word of the peer's atomic plane. Blocking; RDMA only.                              |
| `OneSided::write_word(peer, word, value)` | tx (one-sided) | n/a      | Stores one word of the peer's atomic plane unconditionally: an RDMA WRITE staged in the operation's own landing word. Blocking; RDMA only. |
| `OneSided::cas_word(peer, word, compare, swap)` | tx+rx (one-sided) | n/a | Compare-and-swap on one word of the peer's atomic plane. Returns the value the responder found, so `result == compare` means the swap happened. Blocking; RDMA only. |
| `one_sided()`                      | query     | n/a                  | The one-sided plane as a capability object (`backends::OneSided`: `supported`, `words`, `remote_words`, `post_read`, `post_cas`, `post_write` returning the landing slot, `landing_word`, `set_completion_handler`), or null. The register engine's one-sided batches go through it. RDMA implements it, delivering completions through its one send-queue drain. |
| `offload()`                        | query     | n/a                  | The offload seam (`backends::Offload`: `accepts`, `install`, `install_quorum`, `remove`), or null. The XDP dispatcher on UDP and AF_XDP; null on RDMA. The facade's `*_kernel` routines are its one caller. |

A program receives in one of three ways, all over `poll`. `Commpass::run()`
drives the loop until `stop()`, dispatching every frame to the routines.
`Commpass::step(timeout)` is one iteration, for a program that drives the
loop itself. `Backend::poll(max, sink)` with a `FrameSink` of its own gives a
program the raw frame (a test that checks a frame's length). The library
copies no received frame. A frame is valid until the callback returns unless
the routine takes it: `frame.take()` yields a `net::Held` that keeps the slot
until it is dropped, on the loop thread. A held frame is read, not re-sent
(`held-frame-sent`). A `Held` dropped on another thread releases nothing; the
slot is counted in `stats().leaked_releases` and logged at exit.

The split between the two-sided primitives (`send`, `poll`) and the one-sided
ones (`RemoteMemory::write`, `RemoteMemory::read`, `RemoteMemory::buffer`, the
atomics) maps to RDMA's two planes, and to their wait characteristics. See
[Internals → Memory & buffers](../internals/memory.md) for the buffer
machinery underneath these calls and
[The backends, step by step](../internals/backends-walkthrough.md) for what
each backend does with a frame.

## Capability matrix

|                | UDP | AF_XDP | RDMA |
|----------------|:---:|:------:|:----:|
| `receive`      | yes | yes    | yes  |
| `ack`          | yes | yes    | yes  |
| `quorum`       | yes | yes    | yes  |
| `receive_kernel` | yes | yes    | no   |
| `ack_kernel`     | yes | yes    | no   |
| `quorum_kernel`  | yes | yes    | no   |
| `cron`         | yes | yes    | yes  |
| `timeout`      | yes | yes    | yes  |
| `timeout_kernel` | yes | yes  | no   |
| `multicast()` (the object) | group or loop; null on the broadcast | null | group; null on the fan-out |
| `remote_memory()` (the passive slots) | null | null | yes |
| `one_sided()` (the word plane) | null | null | yes |
| `offload()` (the kernel-side seam) | the XDP dispatcher | the XDP dispatcher | null |

The same matrix, with the io_uring example and the register planes, lives in
[Reference → Support matrix](../reference/support-matrix.md).

## Selection at init

Every node advertises what it supports in its discovery record (see
[Lifecycle → Discovery](lifecycle.md#discovery)). After discovery,
`Commpass::choose_backend` asks `Registry::builtin().choose(local, remotes,
Options::backend)`:

1. With `Options::backend` set: that kind, if `usable`. Usable means every
   record supports it and the entry's `addressable` rule accepts the cluster.
   Otherwise `ConfigError` (`backend-unavailable`): "The {kind} backend is
   not usable by every node of the cluster (the registered backends: …).
   Leave Options::backend unset to let commpass choose the best one."
2. Otherwise the first `usable` kind in the registry's order. None usable is
   the same code with "No backend is usable by every node of the cluster",
   unreachable while UDP is registered.
3. The facade logs "Using backend: {name}", stores the kind
   (`backend_kind()` returns it) and constructs the backend through the
   entry's factory. `backend()` returns the object.

Every node reaches the same answer, since the choice reads records every node
holds alike; nothing confirms it on the wire.

A single-node instance (an empty peer list) constructs no backend.
`backend()` throws `ConfigError` (`plane-unsupported`, "Backend not
initialized") there. The loop runs its timers, and the kernel-side routines
reach the interface's dispatcher through the facade's own offload object.

## Override

Force a specific backend via the `Options` struct:

```cpp
auto instance = Commpass::init(
    "eth0",
    peers,
    Commpass::Options{
        .backend = backends::Kind::AFXDP,
        .log_level            = LogLevel::INFO,
    });
```

A pinned backend is refused at `init` with `ConfigError`
(`backend-unavailable`) when some node does not support it or the cluster
cannot address it. The refusal comes after discovery, since the records
decide. There is no fallback when an override is set, by design. AF_XDP with
two processes on one host without steered, disjoint queue sets is the
addressable case: the reason is said at WARNING, the refusal names the kind.
A plug-in whose entry sets `one_process_per_host` is refused before
discovery, on the peer list, with `ConfigError` (`one-process-per-host`).

!!! tip "Why pin AF_XDP for the kernel-side examples"
    [`examples/ack_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/ack_kernel.cpp)
    and [`examples/quorum_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/quorum_kernel.cpp)
    pin `AFXDP`. On a cluster where RDMA would win the choice, the kernel-side
    routine would be refused at its registration (`plane-unsupported`: RDMA
    has no offload object). Pinning moves the failure to `init`, where the
    refusal names the backend.

## Per-backend `send` semantics

| Backend  | Returns `true` when …                                                                                             | Returns `false` when … (the frame dropped, the slot freed, `stats().send_drops` incremented) |
|----------|-------------------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------|
| UDP      | The kernel socket buffer accepts the datagram (`sendto(2)` with `MSG_DONTWAIT`).                                  | The kernel refuses it now: `EAGAIN` or `EWOULDBLOCK` (the send buffer full), `ENOBUFS`, `ENOMEM`, `ENETUNREACH`, `EHOSTUNREACH`, `ENETDOWN`, `EPERM` (a netfilter drop), `ECONNREFUSED`, `EMSGSIZE`, or `EINTR` twice. Any other errno means the socket is gone under the library: `EnvironmentError` (`socket-io`) out of the loop. |
| AF_XDP   | The descriptor lands in the TX ring; the kernel is woken through a non-blocking `sendto` when the ring asks for it. No wait for the TX completion. | The TX ring is still full after one pass over the completion ring: the frame goes back to the UMEM pool. A refused wake-up is not a `false`: it is retried at the next poll and counted in `stats().tx_wakeups_refused`. |
| RDMA     | `ibv_post_send` accepts the work request. The completion arrives later on the send completion queue.              | `ibv_post_send` refuses the post (the queue full, the pair gone). The slot is released by the completion, reaped by the one drain of the send queue. The drain runs at the head of a post once per batch of 32 posts, or at once when a pool runs low. It runs in the first `poll` after a post that delivers no frame. It runs on every `poll` while a one-sided operation is outstanding. |

In all three cases a `true` from `send` means the packet entered the next
stage of the pipeline, not that it is on the wire. A program that needs "on
the wire" waits in the backend's way: an application-level ack on UDP, the
completion ring on AF_XDP, the send completion queue on RDMA. On RDMA a
completion that later reports an error (a flushed or retried-out send to a
dead peer) is counted in `stats().send_errors`, frees its slot and marks the
peer unreachable. It is never a throw.

## Conditions and the counters

A backend that refuses a frame, a completion that fails, a receive in error,
a stranger's datagram: these are **conditions the loop meets and survives**,
never exceptions. Each is counted in `backend().stats()`, a struct of
`std::uint64_t` the loop thread reads. `Commpass::run()` logs the counters
when it returns: a WARNING line when anything was dropped, failed or is still
held, a DEBUG line otherwise. The
[conditions section of the exception map](../internals/exceptions.md#conditions-that-do-not-throw)
lists every counter. An exception out of `run()` is a condition the loop
cannot recover from: the socket closed under it, a completion queue that
cannot be polled (`EnvironmentError`, `socket-io` or `verbs-poll`). It leaves
the loop stopped: a later `run()` returns at once and every destructor runs.

## Beyond OS bypass

In the longer-term commpass vision, "backend" is an umbrella term for *any*
system component that can improve communication I/O at the end-host:

- **OS-bypass methods**: RDMA, XDP and AF_XDP today; DPDK, Demikernel and
  similar are obvious candidates.
- **Hardware accelerators**: SmartNICs (Mellanox BlueField, Pensando and
  others), hardware timestamping, NIC-side packet classification.
- **Schedulers**: user-space schedulers such as Shenango, Caladan, Shinjuku,
  and ghOSt-derived policies that target microsecond-scale latency-sensitive
  RPCs.
- **System configurations**: CPU pinning, NUMA placement, IRQ affinity,
  busy-polling, kernel tunables. Less glamorous than the rest but often the
  largest practical win.
- **Combinations of the above.**

In modern heterogeneous datacenters these translate into hundreds of distinct
possibilities. The "right tool for the right job" applies to network I/O as
much as anywhere else. Some workloads have a server handle millions of
requests and need an aggressive low-tail-latency scheduler. In others saving
energy matters more, and Linux on its energy-saving governor is the best
answer. The idea commpass embraces is tying *backends* to *actions* through
optimisation options and hiding the engineering under the hood, so the
algorithm code can stay focused on the algorithm.

Today the library ships the three network backends listed above. Everything
in this section is roadmap; the explicit list of roadmap items lives in
[Reference → Support matrix → Roadmap](../reference/support-matrix.md#roadmap).

## Adding a backend

The `Backend` class is in
[`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h);
the contract a backend enters the library with is its registry `Entry`
([`include/backends/registry.h`](https://github.com/swystems/commpass/blob/main/include/backends/registry.h)).
The procedure is [Internals → Adding a backend](../internals/adding-a-backend.md).
It walks the kind, the class and the receive contract, the entry, the
record's blob and the registration. The proof follows: the conformance
suite, the support matrix's row, the scenario matrix's cells.
