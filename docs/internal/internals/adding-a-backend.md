# Adding a backend

!!! info "Source of truth"
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h)
    holds the contract and `backends::Kind`.
    [`multicast.h`](https://github.com/swystems/commpass/blob/main/include/backends/multicast.h),
    [`remote_memory.h`](https://github.com/swystems/commpass/blob/main/include/backends/remote_memory.h),
    [`one_sided.h`](https://github.com/swystems/commpass/blob/main/include/backends/one_sided.h) and
    [`offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/offload.h)
    are the four capabilities.
    [`include/backends/registry.h`](https://github.com/swystems/commpass/blob/main/include/backends/registry.h)
    and [`src/backends/registry.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/registry.cpp)
    are the entry and the process table.
    [`include/system/record.h`](https://github.com/swystems/commpass/blob/main/include/system/record.h)
    is the discovery record and its capability hooks.
    [`tests/support/conformance.h`](https://github.com/swystems/commpass/blob/main/tests/support/conformance.h)
    is the suite a backend passes;
    [`tests/install/`](https://github.com/swystems/commpass/tree/main/tests/install) and
    [`tools/install_consumer.sh`](https://github.com/swystems/commpass/blob/main/tools/install_consumer.sh)
    the install proof;
    [`cloudlab/tools/matrix.py`](https://github.com/swystems/commpass/blob/main/cloudlab/tools/matrix.py)
    the cells. The worked example is the io_uring backend under
    [`examples/backends/io_uring/`](https://github.com/swystems/commpass/tree/main/examples/backends/io_uring):
    built outside the library from the installed headers alone and registered
    by the program. The three shipped backends under
    `include/backends/{udp,afxdp,rdma}/` are the other examples.

A backend is what carries a protocol's frames. It is a class deriving from
`backends::Backend` plus a registry `Entry` that says when a cluster can use
it and how to build it. Everything above it is the same over every backend:
the frame header, the discovery, the loop, the routines, the registers'
message plane. That is what makes a new backend a bounded piece of work, and
nothing of the core is edited for it. The paper's "plug-ins, without modifying
the core source code" is a class, an entry and one call. The steps follow in
the order the pieces are needed, each with what the io_uring example does.

## 1. The kind

`backends::Kind` is a value over the backend's registered name: the 32-bit
FNV-1a of the name (`utils::fnv1a_32`, the hash the payload tag also uses). A
new kind is `Kind("MY_NAME")` and needs no enumerator in the core. The three
shipped names keep their constants: `Kind::UDP`, `Kind::AFXDP` and
`Kind::RDMA`. The name is the contract, case included. It is what the logs,
the records and the matrix print. `to_string` reads it back from the process
table, and prints `kind#<8 hex digits>` for an id nothing registered.
`Registry::find(name)` gives the kind back from its name. It is also what
`Options::backend` and the examples' `--backend` word name. The examples spell
the word in lower case, `io_uring` for `IO_URING` and `afxdp` for `AF_XDP`
(`examples::args::backend_word`, `backend_name`). The discovery record
carries the id with the kind's capability blob. A peer whose program never
registered the kind carries the blob as opaque bytes, skips it with a debug
log, and never chooses the kind.

The example: `examples::uring::Backend::NAME` is `"IO_URING"` and `KIND` is
`Kind(NAME)`, a constant of the header. A registration before `main` thus
needs no initialisation order.

## 2. The class

The class derives from `backends::Backend`. The example is
`examples/backends/io_uring/backend.h`, over the installed headers
`backends/`, `net/`, `mem/`, `system/`, `discovery/` and `utils/`, nothing of
`src/`. The pure virtuals:

- `create_packet(payload_bytes)` and `create_packet(peer, payload_bytes)`.
  A packet of the backend's own memory ending in a zeroed `net::FrameHeader`
  with the magic and the version set. The base writes the tag, the sender and
  the length; the backend never touches the frame header again. A backend
  whose packets carry transport headers forms them at the transmit, from the
  cluster's record of the peer, as AF_XDP does. The position is for a check
  here (`require_peer`), not for the headers; UDP and RDMA ignore it. Check
  the payload against what one packet carries first: `backends::check_payload`
  in `include/backends/payload_limit.h`, `ConfigError` (`payload-too-large`).
  The example takes a SEND slot from its own `mem::BufferedArena`, as the
  UDP backend does.
- `transmit(peer, packet)` and `transmit_broadcast(packet)`. Put a stamped
  packet on the wire. Return `false` when the medium refuses it now: the frame
  dropped, its memory freed, `stats().send_drops` counted. Never throw for a
  condition the loop survives. A packet another backend created throws
  `LogicError` (`foreign-buffer`) at the top of the path; in the example
  the arena's `find_buffer` throws it. A received frame a routine still holds
  is refused before anything is posted: `is_held(slot)`, `LogicError`
  (`held-frame-sent`). The constructor sizes the held flags with
  `size_held_slots(slots)`, the receive pool's size. The example submits a
  `sendmsg` to the ring and frees the slot when the completion comes back. A
  submitted buffer holds until then, which is why a re-sent received frame (an
  ack) is copied into a send slot first.
- The receive contract: `poll(max, sink)` and `readiness_fd()`. Deliver up to
  `max` frames to the sink without blocking, each borrowing the backend's
  memory until the sink returns. Return how many events the call delivered.
  `readiness_fd()` is a descriptor that becomes readable when `poll` would
  deliver, or `-1` for a backend that can only spin; the conformance suite
  requires a descriptor. A frame owns its slot. The backend builds it through
  the base's `frame_for(sender, packet, slot)`, reads `consumed(frame)` after
  the sink, and re-posts the slot only when it was not taken. It implements
  `release_slot(slot)`: the slot back to its pool when the holder's `net::Held`
  dies. The base's `release` calls it on the delivering thread alone; a
  release from another thread is counted in `stats().leaked_releases`. The
  suite's `conformance_frames` checks the rule on every backend. Every frame
  goes through `net::classify` first. A bootstrap straggler and foreign bytes
  are counted (`stats().stragglers`, `stats().foreign`) and dropped, never
  delivered. A late discovery hello is answered
  (`discovery::answer_late_hello`). The example keeps sixty-four `recvmsg`
  submissions outstanding over RECEIVE slots (`POSTED_RECEIVES`) and reaps the
  completion ring in `poll`. It re-posts a slot after its frame was delivered.
  A taken slot is the holder's: the receive gets a fresh arena slot
  (`replace_taken_slot`) and `release_slot` returns the taken one to the pool.
  It hands the loop an eventfd the ring signals on every completion, a send's
  own included. Such a wake delivers no frame, and the loop waits through it.
  The asynchronous-only registration is not used: the kernel signals it from
  an io-wq worker alone, and a receive completed through task-work left the
  loop asleep.

The capabilities, each an object or null:

- `multicast()`: a `backends::Multicast`, one transmission the network fans
  out, the group or the unicast loop. Null when the broadcast is already the
  one transmission; the base's `multicast(packet)` then falls to
  `transmit_broadcast`.
- `remote_memory()`: a `backends::RemoteMemory`, the passive slots: `slots`,
  `buffer`, `write`, `read` and the typed `write<T>` over `packet_for`.
- `one_sided()`: a `backends::OneSided`, the word plane: its posts, its
  completion handler and the blocking `read_word`, `write_word` and
  `cas_word`.
- `offload()`: a `backends::Offload`, a device that takes a kernel-side
  routine's description (`RoutineSpec`). The XDP dispatcher is the one
  implementation (`backends::XdpOffload`), lent by UDP and AF_XDP; see
  [Kernel-side routines → The seam and the handle](../programming-model/kernel-actions.md#the-seam-and-the-handle).

A backend that has one implements the interface and returns the object. RDMA
implements `Multicast`, `RemoteMemory` and `OneSided` as itself, with
`multicast()` null when no group was attached; UDP implements `Multicast` as
itself, null under the limited broadcast. No method of the base throws "not
supported". The facade's `remote_memory()` and `one_sided()` throw when the
object is null: `ConfigError` (`plane-unsupported`) naming the kind.
The example returns null from all four: the loop is its multicast, it has no
planes and no device.

The virtuals with a default a medium may improve on:

- `arm_readiness()`, called before the loop blocks. The default returns
  `false`: nothing arrived since the last poll. The example hands its pending
  submissions to the kernel here and returns whether a completion is already
  queued.
- `acknowledge_readiness()`, called after the descriptor read ready and before
  the next poll. The default does nothing; the example drains its eventfd.
- `idle_policy()`, how the loop waits when nothing else is due. The default is
  `LOW_POWER`, which AF_XDP keeps. UDP and the example return `BALANCED`. RDMA
  returns `SystemConfiguration::power_level`, which its factory maps to
  `HIGH_THROUGHPUT` under `AUTO`. The loop raises what the backend returns to
  the power level, and never lowers it.

The contract's words are on
[Backend implementations → Common shape](backends.md#common-shape) and
[→ The receive contract](backends.md#receive-contract). What the three shipped
backends do for each step is in
[the backends, step by step](backends-walkthrough.md).

The constructor takes what it needs of the `BackendContext` the registry
hands the factory: `cluster`, `interface`, `dispatcher` and `options`. The
dispatcher is the interface's one XDP program, attached on the first call;
UDP and AF_XDP lend it from `offload()`. `options` is a `BackendOptions`, the
per-backend fields:

- `arena`: the geometry every backend builds its pools from.
- `udp_socket_buffer`, `afxdp_umem_frames`, `rdma_multicast`,
  `udp_multicast_group`: the shipped backends' own knobs.
- `queue`: the configured RX queue, `nullopt` for the backend's default.
- `queues`: the request AF_XDP resolves into its queue set.
- `power_level`: the RDMA backend's wait.

The facade fills them from `Commpass::Options`; `queue`, `queues` and
`power_level` come from the instance's `SystemConfiguration`. A knob of a new
backend is a field of both. The example reuses `udp_socket_buffer` and
`arena`.

## 3. The entry

A `static Entry registry_entry()` beside the class. The registry's own lookup,
`Registry::entry(Kind)`, keeps its name.

```cpp
struct Entry {
  Kind kind;
  std::string_view name;      // Kind(name) == kind, or add refuses
  bool one_process_per_host;  // a plug-in's rule, checked on the peer list at init (the shipped three: false)
  bool (*supported)(const system::System &);  // this host, or the record of a remote
  bool (*addressable)(const system::System &local, std::span<const system::RemoteSystem> remotes);
  std::unique_ptr<Backend> (*make)(const BackendContext &);
  std::vector<std::uint8_t> (*capabilities)(const system::LocalSystem &, const BackendOptions &){nullptr};  // null: no blob
  void (*parse_capabilities)(system::RemoteSystem &, std::span<const std::uint8_t>){nullptr};             // null: no blob
};
```

`supported` is the probe the registry runs over the local system and over
every remote, a `system::System` either way. On a remote it runs over the
`RemoteSystem` rebuilt from the record: its flags and the kind's blob. What a
remote can do is what its record carries, never a bit trusted on its own. The
example probes the local kernel for a ring once (`kernel_has_io_uring`,
cached) and takes a remote at its word: the remote probes itself.

`addressable` is the cluster-wide rule, run once every node supports the kind.
AF_XDP's is one process per queue set. Two records of one host must both carry
a steered queue set, and the sets must be disjoint; the sets are read from the
records' AF_XDP blobs.

`one_process_per_host` is checked on the peer list in `Commpass::init`, before
anything is built, when `Options::backend` names the kind: `ConfigError`
(`one-process-per-host`). An automatic choice reaches the kind through
`addressable` instead.

`Registry::add` refuses, with `LogicError` (`bad-argument`):

- an entry without its name or one of its three hooks (`supported`,
  `addressable`, `make`), naming the missing part;
- an entry whose name does not hash to its kind (an entry copied under a new
  name);
- an entry whose id is already registered (the refusal names both);
- any `add` after the first `Commpass::init` sealed the table. Register
  before.

## 4. The discovery record

A backend whose peers must learn something of it before it is built gives the
kind a blob: an address, a key, a capability. `capabilities` writes it from
the local system and the options the backend will be built with.
`parse_capabilities` reads a peer's blob back into its `RemoteSystem`,
`ConfigError` (`peer-record`) on a malformed one. The registry turns the
entries into `system::CapabilityHook`s with `capability_hooks(options)`, each
closing over the options; `DiscoveryRecord::of` and `to_remote` take them.

The record is 85 bytes: 21 common and a 64-byte blob area every kind's blob
shares. The area holds a count byte, then `[id(4)][length(1)][bytes]` per
blob, the id the kind's 32-bit id. So a blob is small. RDMA's is 30 bytes: its
port (20), an atomics flag, an active-Ethernet flag and the four numbers of
`options.arena` in 16 bits each, the geometry every node must share. AF_XDP's
is 9: a steered flag and the 64-bit queue mask. Both go through `net::wire`
(`put_u16`, `get_u16`, `put_u64`, `get_u64`). UDP and the example have none;
the example's port is the record's.

A backend that needs a longer exchange runs a round of its own after
discovery, as RDMA's queue-pair handshake does. That is `discovery::exchange`,
the bootstrap round's other configuration; see
[Cluster → Discovery protocol](cluster.md#discovery-protocol).

## 5. The registration

One call in the program, before its first `Commpass::init`:

```cpp
#include "io_uring/register.h"
examples::uring::register_io_uring(commpass::backends::Registry::builtin());
// then: Commpass::init(iface, peers, {.backend = examples::uring::Backend::KIND})
```

`Registry::builtin()` is the process table. It holds the three shipped
backends in the order `choose` walks, RDMA before AF_XDP before UDP, then what
the program adds. An automatic choice therefore never picks a plug-in: a
plug-in is named. The library is a static archive, so a static initialiser in
the backend's own unit would be dropped by the linker. The explicit call is
the registration; `register_builtin_backends` in `src/backends/registry.cpp`
is the shipped three's. The examples make the call through
`examples::args::register_example_backends()`, every multi-node example's
first statement. It is a no-op without liburing and on a second call, so
`--backend io_uring` is a word like the others.

## 6. The proof

- **The conformance suite.** `tests/support/conformance.h` is the contract as
  assertions. `conformance` sends a burst of twenty frames. The readiness
  descriptor must signal (after `arm_readiness`, acknowledged after); `poll(8)`
  must deliver at most eight per call and, over enough calls, exactly the
  burst. An idle `poll` must return zero within 50 ms. `conformance_frames`
  takes four frames and holds them. No later frame may land in their slots,
  the held frames must read unchanged, a re-send of one is refused
  (`held-frame-sent`), and the releases must reach the backend.
  `conformance_capabilities` reads each capability: null, or an object the
  facade's accessor agrees with. A backend that runs over the loopback adds
  its `TEST(BackendConformance, <Kind>)` beside
  `tests/unit/backends/backend_conformance_udp_test.cpp` in the unit binary.
  The example's is `tests/unit/backends/backend_conformance_io_uring_test.cpp`,
  registered before `main` by a namespace-scope constant. It is skipped, with
  the reason, when the tree was built without liburing. One that needs a device or a
  namespace goes to `tests/privileged/backends/backend_conformance_test.cpp`:
  RDMA on the test interface, AF_XDP over a veth pair. A round trip in
  `tests/privileged/backends/data_path_test.cpp` checks every byte of an echo.
- **The installed headers suffice.** `tests/install/` is a CMake project
  outside the tree that does `find_package(commpass CONFIG)`. `main.cpp` is
  the consumer. `plugin.cpp` compiles the example's `backend.cpp` against the
  installed package, registers it and finds it by name; an include of `src/`
  does not compile there. `tools/install_consumer.sh` installs the configured
  build into a scratch prefix, builds the project against it, runs the
  consumer, then the plug-in when liburing is on the host. The ctest row
  `install_consumer` runs the script under a build without a sanitizer. A
  backend of your own passes the same test by being built the same way.
- **The two-process smoke.** `tools/two_proc_smoke.sh` takes the backend in
  `BACKEND` (`udp`, `afxdp`, `rdma`, `io_uring`): `abd_ycsb` twice on one host
  over the loopback. The ctest row `two_proc_smoke_io_uring` runs it with
  `BACKEND=io_uring` on ports of its own when the `commpass_io_uring` target
  exists; it is privileged and skipped without root.
- **The support matrix.** A row under
  [Backends shipped today](../reference/support-matrix.md#backends-shipped-today),
  or a paragraph like [the example's](../reference/support-matrix.md#the-example-backend).
  Then what the action table says: which routines, which planes, which
  one-sided verbs the kind serves.
- **The scenario matrix.** `cloudlab/tools/matrix.py` gives every word of
  `BACKENDS` (`udp`, `afxdp`, `rdma`) seven cells: `vr f=1` and its killed
  primary, `ukharon ring FD`, `ukharon pull, register plane`, `primitives`,
  `registers, message plane` and its killed replica. A kind the hardware or
  the host must have declares a capability word the `capabilities.yaml` probe
  reports, as `CAP_RDMA` does. The example's is `CAP_IO_URING`: liburing on
  the host and a kernel that allows io_uring (`kernel.io_uring_disabled`). A
  tier without it reports the cells unsupported rather than failed. The
  example's one cell is `pingpong [io_uring]`, a ping-pong of 1000 iterations
  over two hosts. The matrix file of each tier then gains the rows.
- **The pages.** [Backends](../programming-model/backends.md): the kind, the
  selection. [Backend implementations](backends.md): the medium's knobs,
  limits and tables. [The backends, step by step](backends-walkthrough.md):
  one frame out and one in. And the row on this page's source-of-truth list.

## What a backend does not do

The frame header is the base's. Discovery runs over UDP on the identity port
for every backend. The loop, the routines and the register engine's message
plane never name a kind. The kernel-side routines reach a backend through its
`offload()` object. A kind without a device to run them returns null. The
facade then throws `ConfigError` (`plane-unsupported`) for a kernel-side
routine, and `Commpass::is_kernel_action_supported` returns false without
running the XDP probe.
