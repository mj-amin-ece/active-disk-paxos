# Kernel-side routines

A kernel-side routine runs its condition and its updates in an eBPF program at
the interface's XDP hook, not in `run()`. `receive_kernel`, `ack_kernel`,
`quorum_kernel` and `timeout_kernel` each register one. The condition and the
updates are written in the [Condition / Update DSL](dsl.md). At registration
the library turns the DSL into C, compiles it with clang and attaches the
program to the interface.

!!! info "Source of truth"
    - [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h):
      the four `*_kernel` registrations and `is_kernel_action_supported`.
    - [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp):
      what a registration checks and binds before any program exists.
    - [`include/backends/offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/offload.h)
      and [`include/backends/xdp_offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/xdp_offload.h):
      the seam and its XDP implementation.
    - [`include/xdp/programs/subprogs/receive.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/subprogs/receive.h),
      [`quorum.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/subprogs/quorum.h) and
      [`timeout.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/subprogs/timeout.h):
      the three generators.
    - [`include/xdp/gen/snippets.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/snippets.h):
      the C the three programs share.
    - [`include/xdp/quorum_handle.h`](https://github.com/swystems/commpass/blob/main/include/xdp/quorum_handle.h)
      and [`include/meta/receive_action.h`](https://github.com/swystems/commpass/blob/main/include/meta/receive_action.h):
      the quorum's handle and the verdict.
    - [`tests/unit/xdp/golden/`](https://github.com/swystems/commpass/tree/main/tests/unit/xdp/golden):
      the C the three generators produce, pinned byte for byte.
    - For the architectural picture see [Internals → XDP](../internals/xdp.md).

!!! warning "A backend without an offload disables kernel-side routines"
    `Commpass::is_kernel_action_supported()` returns `false` in three cases.
    The backend has no offload: RDMA, or a plug-in without one such as the
    io_uring example. The process cannot load XDP programs: the libbpf probe
    of the XDP and `freplace` program types fails, as it does without the
    privilege. The interface takes no XDP program: the XDP probe, an attach
    and a detach of a trivial program, runs on the first call if no decision
    needed it before. The first two facts are checked first, so a process
    that fails them never touches the interface. The probe throws
    `EnvironmentError` (`xdp-attach`) when another program holds the
    interface for the whole probe window.

    A `*_kernel` call in that state throws `ConfigError` (`plane-unsupported`).
    Without the privilege (CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN, which
    root has) the message is
    `Kernel-side routines attach XDP programs: this process lacks CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN (run as root, or without kernel-side routines)`.
    Otherwise it is
    `Kernel-side routines are not supported on the current backend or interface`.
    See the [capability matrix](backends.md#capability-matrix).

## `receive_kernel`

```cpp
template<typename Payload>
backends::OffloadHandle receive_kernel(const meta::Condition &condition,
                                       const meta::Updates &updates,
                                       meta::ReceiveAction action = meta::ReceiveAction::DROP);
```

When a frame of type `Payload` arrives and `condition` holds, the program:

1. Runs `updates` against the payload bytes and the state the routine names
   (see [Shared state](state.md)).
2. Returns `action` as its verdict: `DROP` by default, `RETX` for an echo to
   the sender, `PASS` to let the frame up the stack (see
   [Receive action](#receive-action)).

A routine reads one state at most: the `State` type its condition and its
updates name. Create it with `create_state<T>` before the registration. The
first routine that names the type moves the object into its eBPF map; every
later routine that names it binds the same map. A routine whose condition and
updates name two `State` types is refused with `LogicError` (`bad-argument`).
So is one naming a type that was never created. A routine that names no state
binds none; its program keeps a one-byte map of its own that nobody reads.

`meta::ReceiveAction` is the verdict's type
([`include/meta/receive_action.h`](https://github.com/swystems/commpass/blob/main/include/meta/receive_action.h));
the `xdp::Receive` sub-program
([`include/xdp/programs/subprogs/receive.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/subprogs/receive.h))
turns it into the XDP action.

## `ack_kernel`

```cpp
template<typename Payload>
backends::OffloadHandle ack_kernel(const meta::Condition &condition, const meta::Updates &updates);
```

A convenience wrapper:

```cpp
receive_kernel<Payload>(condition, updates, meta::ReceiveAction::RETX);
```

The post-update frame goes back to its sender with the addresses swapped and
this node named as its sender (see [The frame on the wire](#the-frame-on-the-wire)).
Worked example:
[`examples/ack_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/ack_kernel.cpp).
The test
[`tests/privileged/xdp/ack_kernel_udp_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/privileged/xdp/ack_kernel_udp_test.cpp)
shows the echo reaching a UDP receiver on another port, and a stranger's frame
with the right tag left unanswered.

## `quorum_kernel`

```cpp
template<typename Payload>
xdp::QuorumHandle quorum_kernel(std::size_t min_quorum,
                                const meta::Condition &condition,
                                const meta::Updates &updates);

template<typename Payload>
xdp::QuorumHandle quorum_kernel(std::size_t min_quorum,
                                const meta::Expression &key,
                                const meta::Condition &condition,
                                const meta::Updates &updates,
                                std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS);
```

The kernel-side form of [`quorum`](communication.md#quorum). In each **round**
the generated program tallies the distinct senders of the matching frames. It
runs `updates` once per round, on the `min_quorum`-th distinct sender's
frame. Every other matching frame is dropped: a repeat voter's, a late one,
one after the round fired. The firing frame itself passes up the stack, so a
user-space `receive` of the type sees the vote that closed the round.
`quorum_kernel` takes no `action`; a `receive_kernel` drops its matching frame
by default.

The first form keeps one round: its key is the constant `0` and its table has
one entry. The second keeps one round per **key**, an expression over the
payload or the state, read from every matching frame
(`meta::Expression("{}", &Payload::op)`: an op number, a view). Worked
example:
[`examples/quorum_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/quorum_kernel.cpp);
the keyed form is exercised by
[`tests/privileged/xdp/quorum_kernel_two_senders_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/privileged/xdp/quorum_kernel_two_senders_test.cpp).

The rounds live in a map of `rounds` entries; a key's entry is `key % rounds`.
Keys increase. A frame whose key is greater than its entry's claims the entry,
and the round it displaces is forgotten. A frame whose key is smaller is a late
vote and is dropped. A round that fired takes no further vote and keeps its
tally as long as no greater key displaces it. Size `rounds` to the rounds the
protocol keeps in flight; the default is `actions::Quorum::DEFAULT_ROUNDS`, 64.

`min_quorum` is a pure threshold: it ends a round and never sizes anything. A
round's bitmap holds one bit per
[position](../internals/cluster.md#positions-the-one-per-remote-key) of the
cluster, and a sender's bit is the position its frame header names. So two
processes on one host are two voters, and a sender counts once. A frame whose
sender position the cluster does not have **never sets a bit**: it is passed
to the stack, where user space applies the same membership rule. The tally is
a `__u8`, so a threshold above 255 is never reached. A threshold of 0 or a
table of 0 is refused with `LogicError` (`bad-argument`); a key naming another
type with `ConfigError` (`dsl-field`). See
[XDP code generation](../internals/xdp-codegen.md#standard-snippets) for the
generated shape.

The returned
[`xdp::QuorumHandle`](https://github.com/swystems/commpass/blob/main/include/xdp/quorum_handle.h)
is a value that must not outlive its `Commpass`. It reaches the rounds through
the map's mmap. `reset()` forgets every round, so the one-round form fires
again on its next `min_quorum` distinct senders. `tally(key)` reads the tally
of the round `key` names, 0 when no open round holds that key; `key` defaults
to 0, the one-round form's. The reset clears the map while the program may be
writing a vote into it. A vote landing during the clear is lost, and its
sender's next vote opens the round. A default-constructed handle throws
`LogicError` (`stale-quorum-handle`) on every operation; `valid()` says so
without a throw.

## `timeout_kernel`

```cpp
template<typename Payload>
backends::OffloadHandle timeout_kernel(std::chrono::nanoseconds timeout,
                                       const meta::Condition &condition,
                                       const meta::Updates &expiry_updates,
                                       const meta::Updates &packet_updates = meta::Updates({}),
                                       meta::ReceiveAction action = meta::ReceiveAction::DROP);
```

Kernel-side **absence** detection: a kernel timer that matching frames re-arm
and whose expiry runs updates on the state. Its user-space twin is the loop's
[`timeout`](timers.md#timeout). The timer is a
[`bpf_timer`](../internals/xdp-codegen.md) in a one-entry map of the program's
own, `timeout_map`.

The timer is **armed at registration**. The object carries a `SEC("syscall")`
program, `arm`, which the registration runs once through `BPF_PROG_RUN`
(`bpf_prog_test_run_opts`). So a peer that never sends its first heartbeat is
suspected after one window. Where the kernel's probe refuses syscall programs,
the first matching frame arms the timer instead and the registration logs a
WARNING. Syscall programs are Linux 5.14's and the timer map is 5.15's, so a
kernel that loads the program has them: the fallback covers a refused probe.
An arming that throws (`EnvironmentError`, `xdp-setup`) removes the routine
again, and the exception reaches the caller.

Every frame of type `Payload` matching `condition`:

1. Runs `packet_updates`, for example to stamp an arrival counter into the
   shared [`State`](state.md).
2. Re-arms the timer to now plus `timeout`.
3. Returns `action` as its verdict. An echo (`RETX`) swaps the addresses, the
   ports and the sender like the receive program does.

If `timeout` elapses with **no** matching frame, the kernel runs
`expiry_updates` in the timer callback and re-arms the timer. Continued
silence fires once per window: the re-arming freeze rule, all in the kernel.
Both the arrival and the decision run in eBPF; user space only reads the
resulting `State`.

The timer callback has no packet in scope, so `expiry_updates` may touch
**only** `State`-derived fields. A packet reference there is refused at
registration with `ConfigError` (`kernel-routine-shape`):
`timeout_kernel expiry updates cannot reference packet fields (the timer callback has no packet)`.

Worked example:
[`examples/fd.cpp`](https://github.com/swystems/commpass/blob/main/examples/fd.cpp)
with `--plane xdp-timer --detect kernel-timer --probe`, a failure detector
whose arrival stamping and freeze-rule decision both run in eBPF. The test
[`tests/privileged/xdp/timeout_kernel_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/privileged/xdp/timeout_kernel_test.cpp)
shows the timer firing without a first frame and the echo of a timeout routine
reaching the sender.

## Receive action {#receive-action}

`meta::ReceiveAction`
([`include/meta/receive_action.h`](https://github.com/swystems/commpass/blob/main/include/meta/receive_action.h))
is the kernel-side verdict: the DSL's third noun, next to the condition and
the updates. The receive and the timeout programs return it after their
updates.

| Value  | What the program returns after `updates`                                                                       |
|--------|----------------------------------------------------------------------------------------------------------------|
| `DROP` | `XDP_DROP` with `RETURN_NOW`. The frame is dropped; the user-space `run()` loop never sees it.                 |
| `RETX` | `XDP_TX` with `RETURN_NOW`, after the echo's rewrite. The frame leaves the same interface, addressed to its sender. |
| `PASS` | `XDP_PASS`. The frame goes up the stack, so the registrations in user space see it too.                        |

`RETURN_NOW` is the dispatcher's flag: a verdict carrying it ends the chain at
this slot, and the later slots never see the frame. `PASS` carries none, so
the chain continues, and the AF_XDP redirect in the last slot can still take
the frame for its socket.

Picking the right value matters. `DROP` is the right default for kernel-side
"side effect only" handlers. `PASS` is what you want if a `receive` in user
space should also observe the frame.

## End-to-end shape

A kernel-side registration looks deliberately like the user-space one. The
difference is the right-hand side: lambdas in user space, the DSL in the
kernel.

=== "User space"

    ```cpp
    instance.ack<Message>(
        [](const auto &, const Message &message) { return message.kind == 3; },
        [](const auto &, Message &message) { message.kind = 2; message.value = 100; });
    ```

=== "Kernel-side (XDP)"

    ```cpp
    instance.ack_kernel<Message>(
        meta::Condition("{} == 3", &Message::kind),
        { U("{} = 2",   &Message::kind),
          U("{} = 100", &Message::value) });
    ```

The kernel-side version skips the syscall round-trip entirely. The trade-off
is that the right-hand side is bound by what the [DSL](dsl.md) can express;
[Communication](communication.md#when-to-pick-user-space-over-the-kernel-side)
has the choice in a table.

## The frame on the wire

A kernel-side routine acts on commpass
[frames](../internals/net.md#frame-header) only: Ethernet, IPv4, UDP, then
the eight-byte frame header, then the payload. The header holds the magic
`0xC5`, the version, the payload type's tag, the sender's position and the
payload length.

The generated programs run `is_commpass_frame` first: an IPv4 Ethernet frame,
the UDP protocol, the destination port this process's own `Options::port`,
the magic and the version. So a process's kernel-side routines act on the
frames addressed to it only, and two processes on one host keep their traffic
apart, on any port. What stays one per interface is the XDP program itself:
the dispatcher of the process that attached it. A second process finds the
interface busy, and its attach throws `EnvironmentError` (`xdp-attach`).

Then every program reads the payload `COMMPASS_FRAME_HDR` bytes after the UDP
header. A frame shorter than the payload type passes to the stack untouched.

Every kernel-side routine checks the header's tag against its payload type's
(`meta::tag_of<P>()`), so, like a `receive` in user space, it sees the frames
of its type only. Registering one claims the tag in the instance's routine
table. A type of another name with the same tag, user-space or kernel-side,
is refused with `ConfigError` (`payload-tag-collision`) before any program is
generated.

Every kernel-side routine acts only on a frame whose header names a member
whose endpoint is the frame's source. `sender_is_member`, generated from the
cluster's remotes (`Cluster::remotes()`), has one case per remote: its
position, its IPv4 address and its UDP port. A frame of another cluster, a
forged sender, a stranger's frame with the right tag or this node's own frame
is passed to the stack. User space applies the same membership rule there,
and `quorum_kernel` counts no vote from such a frame.

An echo (`ack_kernel`, `RETX`) swaps the Ethernet and IP addresses and the UDP
ports and zeroes the UDP checksum. The IP header checksum is kept: swapping
two of its fields leaves the one's-complement sum unchanged, and a zeroed
checksum makes every Linux IP receiver drop the echo. The echo rewrites the
header's sender to the echoing node's position before `XDP_TX`.

The generated helpers the verifier must inline carry
`__attribute__((always_inline))`. The generated C explains its own arithmetic
in comments: the frame header's offsets, the vote bit's byte and bit. What the
verifier's messages point at is readable as it is.

## The seam and the handle

A kernel-side routine crosses one seam between the facade and the backend. A
registration, in order:

1. Claims the payload type's tag in the routine table (`ConfigError`,
   `payload-tag-collision`).
2. Requires the plane with `is_kernel_action_supported()`, else `ConfigError`
   (`plane-unsupported`).
3. For a `timeout_kernel`, refuses a packet reference in the expiry updates
   (`ConfigError`, `kernel-routine-shape`).
4. Binds the one state the routine names, offloading it if it is still plain
   memory (`LogicError`, `bad-argument` for two types or a type never
   created).
5. Describes the routine as a `backends::RoutineSpec`. The description holds
   the kind, the payload's tag and size, the state's map descriptor and size,
   the condition and the updates. The kind's parameters
   follow.
6. Hands it to the instance's `backends::Offload`. On a cluster that is
   `backend().offload()`: the interface's XDP dispatcher for UDP and AF_XDP,
   null for RDMA, which has no XDP hook. A single node has no backend and
   reaches the interface's dispatcher directly (`make_xdp_offload`).

The XDP implementation (`backends::XdpOffload`,
[`include/backends/xdp_offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/xdp_offload.h))
takes the `RoutineSpec` and:

- Answers `accepts` for every routine today. The method is the entry for a
  device with constraints, such as hardware-offloaded XDP.
- Validates every member the condition, the updates and the key name against
  the payload and the state before generating anything (`ConfigError`,
  `dsl-field`).
- Generates the C of the sub-program, compiles it through the store
  (`ConfigError`, `compiler-missing`; `EnvironmentError`, `xdp-compile`) and
  attaches it by `freplace` into the lowest free dispatcher slot
  (`EnvironmentError`, `xdp-setup`). The seventeenth program is refused with
  `ConfigError` (`capacity`). Then it sets the slot's bit of the dispatcher's
  `used` word, so the chain calls the slot only once a program is in it.
- For a `timeout_kernel`, arms the timer when the kernel runs syscall
  programs, else logs the WARNING.

The dispatcher itself is attached on the first install: a program that
registers no kernel-side routine never probes or attaches anything. A
`compiler-missing` refusal is rethrown by the facade naming the kernel-side
routine and its user-space twin. Another device would take the same
description and do what it can with the trees.

`receive_kernel`, `ack_kernel` and `timeout_kernel` return a
`backends::OffloadHandle`, `quorum_kernel` an `xdp::QuorumHandle`. Both are
values that *name* the routine without owning it: a program that discards the
handle keeps its routine for the life of the instance. Neither handle may
outlive its `Commpass`. `remove()` clears the slot's bit of the dispatcher's
`used` word, so no frame calls into the slot while it is detached. Then it
detaches the program, frees the slot for the next registration and steps the
slot's generation. From then on the removed routine's handles are stale, and
using one throws `LogicError` (`stale-offload-handle` or
`stale-quorum-handle`); `names_routine()` and `valid()` say so without a
throw. The counters of a removed quorum are gone with its map. The test
[`tests/privileged/xdp/kernel_routine_removal_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/privileged/xdp/kernel_routine_removal_test.cpp)
pins three facts: the freed slot goes to the next registration, a removed
quorum's handle is refused as stale, a removed routine no longer runs.

## Limitations to know about

- Every field the DSL touches is 1, 2, 4 or 8 bytes and not floating-point:
  `static_assert`s in `meta::expression_argument_transform`, the
  member-pointer formatter of `meta::Expression`. No composite fields. A
  member of another type than the payload, or one past the size of the
  payload or the state, is refused at registration (`ConfigError`,
  `dsl-field`), before any program is generated.
- The eBPF verifier is the ultimate arbiter: a program it rejects fails at
  attach with `EnvironmentError` (`xdp-setup`). The library routes libbpf's
  output, the verifier's words included, to the log at DEBUG. Keep updates
  flat (no loops, no recursion).
- A single XDP dispatcher hosts up to `MAX_PROGRAMS = 16` sub-programs per
  interface, shared by every instance of the process on that interface
  ([`include/xdp/programs/dispatcher.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/dispatcher.h)).
  This caps the kernel-side routines installed at once per interface. An
  AF_XDP instance's socket redirect takes one of them, the highest free slot,
  leaving 15 for its kernel-side routines. A removed routine's slot is free
  again. A registration past the sixteen is refused with `ConfigError`
  (`capacity`), `No more program slots available`.
- A routine's body is compiled by clang at run time when first seen and kept
  in a store keyed by its source and the compile flags. The store is
  `COMMPASS_XDP_CACHE`, else `$XDG_CACHE_HOME/commpass/xdp`, else
  `~/.cache/commpass/xdp`. A node without clang runs `init`, every backend
  and every user-space routine: the dispatcher and the AF_XDP redirect are
  built with the library. Its first kernel-side routine whose program is not
  in the store throws `ConfigError` (`compiler-missing`). The
  message names clang, the store and the routine's user-space twin
  (`receive`, `ack`, `quorum`, `timeout`), which needs no compiler. The
  routine's source is kept under the store's `missing/`: compile it elsewhere
  with the flags the refusal quotes and place the object to run the routine
  there. A store serves the node that made it: the source carries the
  instance's port, position and peers.
- Kernel-side state is shared with user space via
  [`create_state<T>()`](state.md): plain memory before the first routine that
  names the type offloads it into its map, one map per state type. There is
  no implicit synchronisation; design the data flow accordingly.

## Going deeper

- [Shared state](state.md): how `State` is mapped between user and kernel.
- [Condition / Update DSL](dsl.md): the full grammar and examples.
- [Internals → XDP architecture](../internals/xdp.md): the dispatcher, the
  sub-programs, `freplace`, code generation.
- [XDP code generation](../internals/xdp-codegen.md): the builder and the
  snippets behind the three generators.
