# Support matrix

!!! info "Source of truth"
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h):
    `Kind`, the hash of a backend's registered name, and the four capability accessors.
    [`src/backends/registry.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/registry.cpp):
    the order of the shipped backends.
    [`include/backends/`](https://github.com/swystems/commpass/tree/main/include/backends):
    one subdirectory per backend, each with its `registry_entry()`.
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h):
    which actions exist, `is_kernel_action_supported`, `remote_memory`, `one_sided` and `create_register`.
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp):
    `choose_backend` and what the accessors throw.
    [`src/runtime/registers/engine.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/registers/engine.cpp):
    `Engine::create`, which gates a register's plane.
    Update this page in the same change as any of those files.

## Backends shipped today

Sorted by auto-selection priority (highest first), the order of
`register_builtin_backends`:

| `backends::Kind` | Class                              | Header                                                                                                                              | Notes                                                                                          |
|----------------------------|------------------------------------|-------------------------------------------------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------|
| `RDMA`                     | `commpass::backends::rdma::Backend`     | [`include/backends/rdma/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/rdma/backend.h)         | Requires an RDMA port of a verbs device (`libibverbs`) mapped to the cluster interface. No offload object: the kernel-side routines are refused. |
| `AFXDP`                    | `commpass::backends::afxdp::Backend`    | [`include/backends/afxdp/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/afxdp/backend.h)       | Requires a kernel with XDP, EXT programs and the XSKMAP map type, and an interface that takes XDP in SKB mode at least. One process per queue set: two processes on one host share it when both carry a steered queue set and the sets are disjoint (the records' AF_XDP blobs say). Otherwise the cluster cannot address it, on any [`Options::port`](../api.md#init). |
| `UDP`                      | `commpass::backends::udp::Backend`      | [`include/backends/udp/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/udp/backend.h)           | Plain `SOCK_DGRAM` fallback; every host has it. Binds this process's own `Options::port`, so a host can run several.  |

`Commpass::init` selects the highest-priority entry every peer supports and
the cluster can address, unless `Options::backend` pins one. See
[Backends](../programming-model/backends.md).

### The example backend

| `backends::Kind` | Class | Source | Notes |
|---|---|---|---|
| `Kind("IO_URING")`, the constant `examples::uring::Backend::KIND` | `examples::uring::Backend` | [`examples/backends/io_uring/`](https://github.com/swystems/commpass/tree/main/examples/backends/io_uring) | UDP over an io_uring ring (liburing): a backend built outside the library from the installed headers and registered by the program ([adding a backend](../internals/adding-a-backend.md)). Not in the auto-selection: UDP precedes it in the table and every host has UDP. Named with `--backend io_uring` or `Options{.backend = examples::uring::Backend::KIND}`, after `register_example_backends()` of `examples/protocols/args.h`. The routines and the timers as UDP's; `multicast` by the unicast loop, no object; no remote memory, no one-sided plane, no offload. Built when liburing is found (`COMMPASS_IO_URING`: AUTO, ON or OFF). |

## Action × backend support

Communication primitives and routines ([`receive`, `ack`, `quorum`](../api.md#communication-primitives-and-routines))
are dispatched by the instance's loop. They work over any backend that
implements the receive contract (`Backend::poll` and its readiness
descriptor) and `Backend::send`. Today every backend does.

Kernel-side routines ([`receive_kernel`, `ack_kernel`, `quorum_kernel`, `timeout_kernel`](../api.md#kernel-side-routines))
need the backend's offload object (`backend().offload()`, a
`backends::Offload`). It is the interface's XDP dispatcher on `UDP` and
`AFXDP`, null on `RDMA` and `IO_URING`. `Commpass::is_kernel_action_supported`
checks three facts: the process loads XDP programs, the offload object
exists, and the interface takes an XDP program (the probe, run on the first
call). A routine registered where it returns false is refused with
`ConfigError` (`plane-unsupported`), the message naming the privilege or the
backend. The generated programs match a commpass frame by the frame header's
magic and version and by the process's own `Options::port`. A non-default
port works, and co-hosted processes keep their traffic apart. They see the
frames of their payload type alone (the header's tag). `quorum_kernel`
counts the sender positions the headers carry, each checked to be a position
of the cluster, so two processes on one host are two voters. One XDP
dispatcher per interface and process remains.

|                | UDP | AF_XDP | RDMA | IO_URING (example) |
|----------------|:---:|:------:|:----:|:------------------:|
| `receive`      | yes | yes    | yes  | yes |
| `ack`          | yes | yes    | yes  | yes |
| `quorum`       | yes | yes    | yes  | yes |
| `receive_kernel` | yes | yes    | no   | no |
| `ack_kernel`     | yes | yes    | no   | no |
| `quorum_kernel`  | yes | yes    | no   | no |
| `timeout_kernel` | yes | yes    | no   | no |
| `cron`         | yes | yes    | yes  | yes |
| `timeout`      | yes | yes    | yes  | yes |
| `multicast` (the call) | yes¹ | yes¹  | yes² | yes (the loop) |
| Multicast object (`backend().multicast()`, `backends::Multicast`) | group or loop; null on the broadcast¹ | null | group; null on the fan-out² | null |
| Remote memory (`backend().remote_memory()`, `backends::RemoteMemory`: `slots`, `buffer`, `write`, `read`³) | null | null | yes | null |
| One-sided plane (`backend().one_sided()`, `backends::OneSided`: the posts and the blocking `read_word`, `write_word`, `cas_word`) | null | null | yes⁴ | null |
| Offload (`backend().offload()`, `backends::Offload`) | XDP dispatcher | XDP dispatcher | null | null |
| Register primitives, message plane (`create_register`)⁵ | yes | yes    | yes  | yes |
| Register primitives, one-sided plane⁶ | no  | no     | yes | no |

`RemoteMemory::write` and `RemoteMemory::buffer` are one-sided RDMA writes
into a peer-owned slot and the local slot they land in; see
[`examples/passive.cpp`](https://github.com/swystems/commpass/blob/main/examples/passive.cpp).
RDMA returns the object from `remote_memory()`. UDP and AF_XDP return null,
and `Commpass::remote_memory()` throws `ConfigError`
(`plane-unsupported`), "the UDP backend has no remote memory (passive
slots)". No method of `backends::Backend` throws "not supported": a
capability is an object or null.

¹ UDP `multicast()` is one datagram to the IP multicast group
`Options::udp_multicast_group` names, which every process joins on the
cluster interface; the members alone receive it. Without a group it is one
datagram to the limited broadcast address (255.255.255.255), which the
network replicates; receivers drop their own looped-back copy. Both are
addressed to the sending process's own `Options::port`. A cluster whose
processes chose different ports takes the unicast loop over the peers
instead, decided once at construction and logged at INFO. AF_XDP transmits
one L2-broadcast frame to this process's port, forming every header itself.
When the ports differ it sends one frame per peer at its own port: the same
decision as UDP's.

² RDMA `multicast()` is hardware UD multicast: one post to a group address
handle, the fabric replicates. The group is built when the cluster
interface's port is an active Ethernet (RoCE) port of a hardware device on
every node, a cluster-wide decision from the discovery records. Otherwise
every node runs the unicast fan-out: a native InfiniBand port would need a
subnet-manager join, not implemented, and a software device (soft-RoCE) has
no group. `Options::rdma_multicast = OFF` forces the fan-out; a cluster of
one has nobody to reach.

³ One-sided RDMA READ over a dedicated RC queue pair per remote: READ and the
atomics need a reliable connection, which the UC pairs of the two-sided path
are not. Blocks until the data lands in the local passive slot. The pair's
retry policy is fail-fast on hardware: a dead peer errors out in about 2 ms,
since the caller blocks. On a software device (soft-RoCE) it is patient: a
dead peer errors out within half a second.

⁴ `OneSided::words`, `OneSided::read_word`, `OneSided::write_word` and
`OneSided::cas_word` address a peer's
[atomic word plane](../internals/backends.md#atomic-word-plane), a separately
registered array of naturally aligned 64-bit words, over the same RC channel.
On UDP and AF_XDP `one_sided()` is null and `Commpass::one_sided()` throws
`ConfigError` (`plane-unsupported`), "the UDP backend has no
one-sided plane". On an RDMA device without atomics (the `atomic_cap` probe
returned `IBV_ATOMIC_NONE`, or the atomic-flagged memory registration
failed), the three operations throw `ConfigError` (`plane-unsupported`), but
`OneSided::words()` returns 0. It is the capability question, and 0 is also
what such a node advertises to its peers; `OneSided::supported()` answers it
as a `bool`. A `CLIENT`-role node advertises 0 words whatever its device.
[`examples/atomic.cpp`](https://github.com/swystems/commpass/blob/main/examples/atomic.cpp)
is the two-node smoke test.

⁵ Not an action: `Commpass::create_register<T>` is a registration-phase call
returning a blocking client handle for the **unsafe per-replica primitives**
(read, write and compare-and-swap on one named replica, batched). It is
listed here because "which backends does it need?" is the question this page
answers. A register's plane is `Plane::AUTO` by default: the one-sided plane
when every gate of footnote ⁶ holds, the message plane otherwise, the choice
logged once at INFO. `Plane::MESSAGE` serves the primitives from the
replica's loop over `Backend::send` and `poll`, exactly like the routines in
user space, so it works on every backend, the io_uring example included.
Without peers it works on none: a single `MEMBER` node is its own
one-replica cluster and serves its slot in-process. Quorum algorithms on top
([`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h)
is the reference) inherit whatever the plane supports.

⁶ `Plane::ONE_SIDED` serves a register's primitives straight from the
replica's NIC: `read` a one-sided READ, `cas` a one-sided CAS, `write` a
posted one-sided WRITE, zero replica CPU. It runs on the atomic word plane of
footnote ⁴, so it needs RDMA and a device that serves atomics.
`Engine::create` checks five gates in order:

- the value is exactly one 8-byte word;
- the backend has a one-sided plane;
- the local NIC serves atomics;
- a word is left on the local plane;
- every replica peer's advertised plane covers this register's word.

A `system::Role::CLIENT` peer hosts no words, advertises 0 and is not
consulted (see [Membership roles](../programming-model/registers.md#membership-roles)).
An explicit `Plane::ONE_SIDED` throws at the first gate that fails:
`ConfigError` (`plane-unsupported`) for a missing plane or atomics,
`ConfigError` (`register-config`) for the others. There is no automatic
fallback for an explicit request; `Plane::AUTO` takes the message plane
instead. `Commpass::one_sided_supported()` and `one_sided_words_left()` are
the predicates to ask beforehand. See
[Registers → The two planes](../programming-model/registers.md#the-two-planes).

## Roadmap {#roadmap}

The longer-term commpass vision treats *backend* as an umbrella for anything
that can improve communication I/O at the end-host
([Backends → Beyond OS bypass](../programming-model/backends.md#beyond-os-bypass)).
None of the items below ships today; they are roadmap. io_uring exists as the
example backend, not as a shipped entry.

### Additional OS-bypass methods

| Candidate    | Notes                                                                                |
|--------------|---------------------------------------------------------------------------------------|
| DPDK         | User-space poll-mode driver; would slot in as another registry entry.                    |
| Demikernel   | Library-OS-style network stack with first-class kernel bypass.                        |
| io_uring     | Done as the example backend ([`examples/backends/io_uring/`](#the-example-backend)); a shipped entry is roadmap. |

### Hardware accelerators

| Candidate              | Notes                                                                       |
|------------------------|------------------------------------------------------------------------------|
| SmartNIC offload       | Mellanox BlueField, Pensando, Marvell: push the kernel-side routines further down.      |
| XDP hardware mode      | `XDP_FLAGS_HW_MODE` on a NIC whose driver offloads the program. `system::XdpSupport::HW` and `xdp::AttachMode::HW` already name it, and `Offload::accepts` is where an attach mode's constraints would go. |
| NIC hardware timestamping | Higher-fidelity timing for `cron` and `timeout`, beyond the system clock.   |

### Schedulers

Inspired by the academic prototypes catalogued in
[Reference → Further reading](resources.md#userspace-schedulers-low-tail-latency-rpc-context):
Shenango, Caladan, Shinjuku, ghOSt-style policies. Selection would
follow the same priority-list pattern as backends.

### System configurations

CPU pinning, NUMA placement, IRQ affinity, busy-polling, page-size
choices, scheduler tunables. Often the largest practical win on a given
machine. Today `Options::system` covers the CPU placement, the interrupt
placement and the power level; see
[System configuration](../programming-model/system-configuration.md). The
rest is set by hand outside commpass.

### Optimisation options

A per-action options grammar such as `HIGH_THROUGHPUT | STABLE_LATENCY`,
`COPY | NO_COPY`, `WAIT | NO_WAIT`, `ACTIVE | PASSIVE`, `BROADCAST` is
roadmap. Some of those distinctions exist today in another form.
`RemoteMemory::write` is the active/passive split, `Backend::poll` copies no
received frame, and `async::Policy` (`HIGH_THROUGHPUT`, `BALANCED`,
`LOW_POWER`) is the wait choice; see
[Backends → Communication primitives](../programming-model/backends.md#communication-primitives)
and [Async → Policy](../programming-model/timers.md#policy). A unified
options grammar across all action types is roadmap.

### Adding any of the above

If you implement a new bypass backend, add a row to
[Backends shipped today](#backends-shipped-today) and a registry entry.
The procedure lives in
[Internals → Adding a backend](../internals/adding-a-backend.md).
For non-network "backends" (schedulers, system configurations,
hardware-accelerator hooks) the abstraction does not exist yet: design it
before coding.
