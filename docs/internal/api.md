# API Reference

!!! info "Source of truth"
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h)
    and [`include/commpass/options.h`](https://github.com/swystems/commpass/blob/main/include/commpass/options.h)
    (the `Options` struct), with
    [`include/system/configuration.h`](https://github.com/swystems/commpass/blob/main/include/system/configuration.h)
    (`SystemConfiguration`),
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h)
    (the sends),
    [`include/runtime/registers/register.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/register.h),
    [`include/runtime/registers/core.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/core.h)
    and [`include/runtime/registers/deadline.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/deadline.h)
    (the register handles),
    [`include/runtime/async/timer_handle.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/timer_handle.h),
    [`include/backends/offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/offload.h)
    and [`include/xdp/quorum_handle.h`](https://github.com/swystems/commpass/blob/main/include/xdp/quorum_handle.h)
    (the timer and kernel-side handles). The signatures below are copied from those headers. If they ever drift,
    the headers win. Update this page in the same change.

The registrations, the timers, the registers and the lifecycle calls are members of the `commpass::Commpass` class. The
sends are not. `send`, `broadcast` and `multicast` are members of the backend, reached through `backend()`
([the sends](#sends)). The class is not copyable and it moves. Its state is behind one pointer, so a move is a pointer
swap and the references its accessors returned stay valid. An instance is constructed by the static `init` factory.

Pinned by: `SingleNode.IsMovableAndItsReferencesSurvive`.

For task-oriented walkthroughs see the [Programming model](programming-model/index.md) section.

## `Commpass::init` {#init}

```cpp
static Commpass init(const std::string &default_interface, const RemoteNodesList &remote_nodes = {},
                     const Options &options = {});
```

Sets up the local system on `default_interface`, discovers the peers of `remote_nodes`, and chooses the
[backend](programming-model/backends.md) through the registry:

- With `Options::backend` set, the backend is that kind. When some node cannot use it, `init` throws `ConfigError`
  (`backend-unavailable`); no other kind is tried.
- With `Options::backend` unset, the backend is the first kind every node can use, in the registry's order: RDMA,
  AF_XDP, UDP.

```cpp
// (name, "ip[:port]"): the port is optional and defaults to constants::DEFAULT_PORT
using RemoteNodesList = std::vector<std::pair<std::string, std::string>>;

// include/commpass/options.h
namespace detail {
struct CommpassOptions {
  std::optional<backends::Kind> backend{std::nullopt};
  LogLevel log_level{Logger::DEFAULT_LEVEL};
  system::SystemConfiguration system{};
  system::Role role{system::Role::MEMBER};
  std::uint16_t port{constants::DEFAULT_PORT};
  int udp_socket_buffer{16 * 1024 * 1024};
  int afxdp_umem_frames{4096};
  mem::ArenaGeometry arena{};
  backends::RdmaMulticast rdma_multicast{backends::RdmaMulticast::AUTO};
  std::optional<net::IpAddress> udp_multicast_group{std::nullopt};
  std::chrono::nanoseconds balanced_grace{DEFAULT_BALANCED_GRACE};   // 200 us
  std::optional<std::chrono::milliseconds> bootstrap_timeout{std::nullopt};
};
}  // namespace detail
using Options = detail::CommpassOptions;   // Commpass::Options

// include/system/configuration.h
struct SystemConfiguration {
  IsolationLevel isolation_level{IsolationLevel::NONE};
  KernelIsolatedCores kernel_isolated_cores{KernelIsolatedCores::IGNORE};
  async::Policy power_level{async::Policy::AUTO};
  std::vector<unsigned> cores{};
  std::vector<unsigned> queues{};
};
```

What `init` does, in order:

1. Checks `Options::backend` and `Options::port`, before any privileged work.
2. Applies `log_level` before the interface is described, and on a single node as well.
3. Checks `udp_multicast_group`, describes `default_interface` and checks `system.queues` against it.
4. Records the role and the port on the local system, so the discovery record carries them.
5. Returns when the peer list is empty. That instance is a single node. It has no backend, and `init` has not touched
   XDP.
6. Runs the XDP probe when AF_XDP is a candidate. AF_XDP is a candidate when `Options::backend` asks for it, or when
   the choice is automatic and the process may attach XDP programs. Attaching takes root, or `CAP_NET_ADMIN` with
   `CAP_BPF` or `CAP_SYS_ADMIN`. Without the privilege an automatic choice says so at INFO and runs over UDP or RDMA.
7. Resolves the peer list. Each entry is a `(name, "ip[:port]")` pair, and the entry at this process's `(IP, port)`
   is self. A node's position is its index in the list sorted by `(IP, port)`.
8. Runs discovery, in which the node trades its record with every peer.
9. Chooses the backend and constructs it through the registry.

Several instances may live in one process when each binds its own port.

`init` throws, in the order of the steps:

- `ConfigError` (`unknown-backend`) when `Options::backend` names a kind no backend is registered for.
- `ConfigError` (`one-process-per-host`) when the backend `Options::backend` names serves one process per host and the
  list puts two processes on one host. No built-in backend sets that flag.
- `ConfigError` (`invalid-option`) when `port` is 0. `bind(2)` would assign an ephemeral port no peer could address.
- `ConfigError` (`udp-multicast-group`) when `udp_multicast_group` is not a multicast address. Checked before
  anything is built, on a single node too.
- `ConfigError` (`invalid-option`) when `default_interface` is empty.
- `EnvironmentError` (`no-interface`) when `default_interface` names no interface of the host. The same code when
  a peer list is given and the interface has no IP address.
- `EnvironmentError` (`interface-query`) when the kernel refuses an ethtool query of the interface's features.
- `EnvironmentError` (`loop-descriptor`) when the loop's wake descriptor cannot be created.
- `ConfigError` (`queues`) when `system.queues` names a queue the interface lacks.
- `EnvironmentError` (`xdp-attach`) when the XDP probe is refused. That happens when AF_XDP is asked for without the
  privilege, and when another program holds the interface for the whole probe window.
- `ConfigError` (`invalid-address`) when a peer-list entry is malformed, or two entries name one `(IP, port)`.
- `ConfigError` (`peer-list-without-self`) when no entry names this process.
- `ConfigError` (`invalid-option`) when the interface has an RDMA port and a number of `arena` is above 65535, the
  most the discovery record carries.
- `EnvironmentError` (`socket-setup`) when the discovery socket cannot be created or bound, on a busy port for
  instance. `EnvironmentError` (`socket-io`) when a send or a receive of discovery fails.
- `ConfigError` (`peer-list-mismatch`) when a peer numbers itself at another position than this node's list gives it,
  which means the two lists differ.
- `EnvironmentError` (`peer-unreachable`) when `bootstrap_timeout` expires with peers still missing.
- `ConfigError` (`backend-unavailable`) when the kind asked for is not usable by every node, or no kind is.

What the chosen backend's constructor throws propagates. The option checks among those throws:

- `ConfigError` (`slot-exceeds-mtu`): UDP or AF_XDP with `arena.slot_bytes` above the interface's MTU.
- `ConfigError` (`invalid-option`): AF_XDP with a slot above its 4096-byte UMEM frame, or with `afxdp_umem_frames`
  that is not a power of two of at least 4096.
- `ConfigError` (`queues`): AF_XDP with several queues on a NIC that steers, or a proper subset on one that does not.
- `ConfigError` (`peer-record`): RDMA with a peer whose `arena` differs from this node's.

Pinned by: `SingleNode.LogLevelOptionApplies`, `Unprivileged.ASingleNodeOverUdpNeedsNoRoot`,
`Unprivileged.TwoUdpInstancesInOneProcessExchangeAFrame`, `Unprivileged.AnEmptyInterfaceNameIsRefusedByCode`,
`Unprivileged.AnUnknownInterfaceNameIsRefusedByCode`, `UdpMulticast.ANonMulticastGroupIsRefusedByCode`,
`Registry.AnUnregisteredBackendIsRefusedByName`, `Registry.ANamedBackendNoNodeCanUseIsRefusedByName`,
`PeerListMismatch.APeerWithAnotherListIsRefusedByCode`.

### `Options` {#options}

Every field has a default; a program sets the ones it needs.
[System configuration](programming-model/system-configuration.md) presents the same fields by task.

| Field | Type | Default | What it sets |
|---|---|---|---|
| `backend` | `std::optional<backends::Kind>` | `std::nullopt` | The backend kind to use; unset, the registry chooses ([Selection at init](programming-model/backends.md#selection-at-init)). |
| `log_level` | `LogLevel` | `Logger::DEFAULT_LEVEL`, which is `LogLevel::WARNING` | The log level of the process, applied before `init` describes the interface ([Logging](internals/logging.md)). |
| `system` | `system::SystemConfiguration` | `{}` | The system configuration: the five fields of the second table. |
| `role` | `system::Role` | `system::Role::MEMBER` | `MEMBER` hosts a slot of every register and counts in quorums; `CLIENT` issues operations and hosts nothing ([Membership roles](programming-model/registers.md#membership-roles)). |
| `port` | `std::uint16_t` | `constants::DEFAULT_PORT`, which is 13254 | This process's UDP port, from 1 to 65535: discovery, the RDMA bring-up and the UDP and AF_XDP frames use it. |
| `udp_socket_buffer` | `int` | `16 * 1024 * 1024`, 16 MB | The size asked for the UDP data socket's kernel receive and send buffers; `0` keeps the kernel defaults ([UDP](internals/backends.md#udp)). |
| `afxdp_umem_frames` | `int` | `4096` | How many frames the AF_XDP UMEM holds, the AF_XDP counterpart of `udp_socket_buffer`: a power of two, at least 4096 ([AF_XDP](internals/backends.md#af_xdp)). |
| `arena` | `mem::ArenaGeometry` | `{}`: `slot_bytes` 1500, `receive_slots` 4096, `send_slots` 2048, `landing_slots` 16 | The slot size and the three pools every backend builds its arena from ([The geometry](internals/memory.md#the-geometry)). |
| `rdma_multicast` | `backends::RdmaMulticast` | `backends::RdmaMulticast::AUTO` | `AUTO` attaches a hardware multicast group when every node has an active RoCE port; `OFF` always takes the unicast loop ([The multicast group](internals/backends.md#the-multicast-group)). |
| `udp_multicast_group` | `std::optional<net::IpAddress>` | `std::nullopt` | The IP multicast group the UDP backend joins and `multicast` sends to; unset, `multicast` is one datagram to the limited broadcast address. |
| `balanced_grace` | `std::chrono::nanoseconds` | `detail::DEFAULT_BALANCED_GRACE`, 200 µs | How long a `Policy::BALANCED` loop keeps polling after an event before it blocks; zero blocks at once ([The wait mode](programming-model/timers.md#wait-mode)). |
| `bootstrap_timeout` | `std::optional<std::chrono::milliseconds>` | `std::nullopt` | The budget of each bootstrap round; unset, discovery and every exchange round wait forever for the missing peers ([Retransmission](programming-model/lifecycle.md#retransmission)). |

The fields of `system`, a `system::SystemConfiguration`:

| Field | Type | Default | What it sets |
|---|---|---|---|
| `isolation_level` | `system::IsolationLevel` | `NONE` | `BALANCED` and `HIGH_PERFORMANCE` give the instance its cores and pin the loop thread, at `run()` ([CPU & isolation](internals/isolation.md)). |
| `kernel_isolated_cores` | `system::KernelIsolatedCores` | `IGNORE` | `PREFER` and `REQUIRE` adopt the cores the operator reserved at boot with `isolcpus=` ([Kernel-isolated cores](internals/isolation.md#kernel-isolated-cores)). |
| `power_level` | `async::Policy` | `async::Policy::AUTO` | The floor under an idle loop's wait. `AUTO` sets none, `HIGH_THROUGHPUT` and `BALANCED` raise a less demanding backend's wait, `LOW_POWER` raises nothing ([The power level](internals/isolation.md#power-level)). |
| `cores` | `std::vector<unsigned>` | empty | The instance's cores; empty, `run()` chooses one by topology ([Placement](internals/isolation.md#placement)). |
| `queues` | `std::vector<unsigned>` | empty | The NIC's RX queues this process asks for, fixed at `init`; empty, the backend's default ([The queue set](internals/backends.md#queue-set)). |

Notes on the fields:

- `backend`: a program writes `backends::Kind::UDP`, `backends::Kind::AFXDP`, `backends::Kind::RDMA`, or
  `backends::Kind("<name>")` for a backend it registered.
- `system` is read at `init` and applied by the prologue of [`run`](#run), unless [`config_options`](#config_options)
  replaces it first. `queues` alone is fixed at `init`. A program that only calls [`step`](#step) never runs the
  prologue, so no isolation is applied and the loop gets no wait floor.
- `power_level`: under `AUTO`, RDMA spins, UDP polls for `balanced_grace` after an event and then blocks, and AF_XDP
  blocks. `HIGH_THROUGHPUT` makes every loop spin, and holds the cores' power state from `run()` to the instance's
  end. `BALANCED` makes an AF_XDP loop poll for the grace before it blocks. `LOW_POWER` cannot lower a backend's own
  wait, so a UDP loop keeps its grace. RDMA is the exception. Its backend reads the level at `init` as its own wait,
  so under `LOW_POWER` its loop blocks on the completion channel.
- `port`: a peer is addressed by its `(IP, port)` pair, so several commpass processes can share one host. Name each
  in the peer list as `ip:port` ([Peer addresses](programming-model/lifecycle.md#peer-addresses)). AF_XDP serves two
  processes on one host only when both have steered, disjoint queue sets.
- `arena`: an RDMA cluster needs the same geometry on every node, because a peer computes the landing addresses from
  it. UDP and AF_XDP need no agreement.
- `udp_multicast_group`: when a peer listens on another port than this process, `multicast` and `broadcast` send one
  datagram per peer, whatever this field says. The UDP backend decides that once, at construction, and logs it at INFO.
  `backend().multicast()` returns the multicast object: on UDP, the joined group or the unicast loop. It returns null
  when the backend has no such object, and `multicast` then sends through `broadcast`. On UDP that is one datagram to
  the limited broadcast address. The object's `is_group()` says whether `multicast` reaches the cluster's members
  alone.
- `bootstrap_timeout`: the budget is per round, not cumulative. Discovery gets the full value, and so does every
  `discovery::exchange` round after it. On expiry the round throws `EnvironmentError` (`peer-unreachable`) and the
  message names the peers that never answered. The deadline is checked when the receive wakes up, so the throw can come
  one `constants::BOOTSTRAP_RETRANSMIT` (150 ms) late. An automated run wants a value, because a mistyped peer list
  otherwise waits forever in silence.

The failures the fields can cause are in the throws lists of [`init`](#init) and [`run`](#run).

Pinned by: `Loop.ThePowerLevelFloorsTheWaitMode`, `Loop.AnIdleStepWaitsByThePowerLevel`,
`Unprivileged.TheBalancedGraceIsPlumbedFromTheOptions`, `Loop.AZeroGraceBlocksAtOnce`.

## Communication primitives and routines

The communication primitives are the sends and `receive`; the routines are `ack` and `quorum`. The sends are calls
on the backend. `receive`, `ack` and `quorum` are registered on the instance and take typed lambdas:

- The condition signature is `bool(net::Position, const Payload &)`, the update signature
  `void(net::Position, Payload &)`. The position is the sender's (see
  [`include/meta/lambda.h`](https://github.com/swystems/commpass/blob/main/include/meta/lambda.h)).
- An update may take a third parameter, `void(net::Position, Payload &, net::Frame<> &)`, when it wants the frame the
  payload arrived in. A `receive` or a `quorum` may then call `frame.take()` and keep the slot past the callback as a
  `net::Held`. `ack` accepts the form, but its frames are not takable, since the ack sends them back
  ([Network types → Frame](internals/net.md#frame)).
- Passing `std::true_type{}` as the condition means every frame of the type passes. The library's size check still
  applies. A frame too short to hold `Payload` never reaches the update.
- Two payload types whose names hash to one frame tag cannot coexist on one instance. The second registration throws
  `ConfigError` (`payload-tag-collision`).

For the conceptual walk-through see
[Programming model → Communication primitives and routines](programming-model/communication.md).

Pinned by: `RoutineTable.AThreeParameterUpdateReceivesTheFrame`,
`ActionsLifetime.ConstantConditionShortFrameDoesNotRunUpdate`, `RoutineTable.TwoTypesWithOneTagAreRefused`.

### `send`, `broadcast`, `multicast` {#sends}

```cpp
// include/backends/backend.h: members of backends::Backend
template<Sendable T>
bool send(net::Position peer, T &data, const CopyFunction<T> &copy = copy_into<T>);
template<Sendable T>
bool multicast(T &data, const CopyFunction<T> &copy = copy_into<T>);

bool send(net::Position peer, net::Packet<mem::ViewBuffer> &packet);
bool broadcast(net::Packet<mem::ViewBuffer> &packet);
bool multicast(net::Packet<mem::ViewBuffer> &packet);
```

The sends are not members of `Commpass` and are not registered. A program calls them on `instance.backend()`, from
the loop thread:

```cpp
Probe probe{5};                                                    // any Sendable type
instance.backend().send(instance.cluster().position("b"), probe);  // to the peer the list names "b"
instance.backend().multicast(probe);                               // to every peer, in one transmission
```

- The typed forms build a packet in the backend's memory, copy `data` into it and send it. The frame carries the
  tag of `T`, so the routines the peer registered for `T` get it. `Sendable` is any type that is not a reference, a
  pointer or a buffer.
- The packet forms send a packet that the same backend's `create_packet` returned, with its payload written.
- `send` goes to one peer, named by its `net::Position`. `broadcast` goes to every peer. `multicast` is one
  transmission the network fans out. It goes through the multicast object when the backend has one, and through the
  broadcast otherwise.
- Each returns `bool`. `false` means the backend refused the frame. The frame is dropped, its slot freed, and the drop
  counted in `stats().send_drops`. `true` means the backend took the frame, not that it is on the wire.
- `send` throws `LogicError` (`unknown-position`) when `peer` is self or outside the cluster, before a slot is taken.
  It throws `LogicError` (`foreign-buffer`) for a packet this backend did not create, and `LogicError`
  (`held-frame-sent`) for a frame a routine holds.
- A single node has no backend. `backend()` throws there, so it has nothing to send to.
- The backend does not check the calling thread. A send from another thread goes through [`post`](#post).

What each backend does with a send is in
[Backends → Communication primitives](programming-model/backends.md#communication-primitives) and
[Per-backend `send` semantics](programming-model/backends.md#per-backend-send-semantics).

Pinned by: `BackendPosition.ASendToSelfOrPastTheClusterIsRefusedBeforeASlotIsTaken`,
`BackendCapabilities.AMulticastObjectIsUsedBeforeTheBroadcastFallback`,
`Unprivileged.TwoUdpInstancesInOneProcessExchangeAFrame`.

### `receive` {#receive}

```cpp
template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
void receive(CondFunc &&condition, UpdateFunc &&update);
```

For every received frame of type `Payload` whose payload passes `condition`, runs `update`. Both run on the loop
thread, inside the poll that delivered the frame.

### `quorum` {#quorum}

```cpp
template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
void quorum(std::size_t min_quorum, CondFunc &&condition, UpdateFunc &&update);

template<typename Payload, meta::round_key<Payload> KeyFunc, meta::is_condition<Payload> CondFunc,
         meta::is_update<Payload> UpdateFunc>
void quorum(std::size_t min_quorum, KeyFunc &&key, CondFunc &&condition, UpdateFunc &&update,
            std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS);
```

Tracks the distinct senders whose frames pass `condition`, once per sender position. Runs `update` exactly once, on
the `min_quorum`-th distinct sender's frame. Later frames, repeat votes included, run nothing.

The keyed form keeps one tally per round. A frame's round is `key(payload)`, a
`std::uint64_t(const Payload &)`: an op number, a view. The rounds live in a direct-mapped table of `rounds` entries.
A key maps to entry `key % rounds`. Keys are expected to increase:

- A greater key claims the entry. The displaced round is counted in `routines().quorum_evictions()` when it had not
  fired.
- A smaller key is a late vote. It is counted in `routines().quorum_late_votes()` and dropped.

`actions::Quorum::DEFAULT_ROUNDS` is 64; a protocol with a replication window passes the size of its window.

A threshold of 0 or a table of 0 rounds throws `LogicError` (`bad-argument`). A threshold above the number of
positions in the cluster never fires, and the registration says so with a WARNING.

Examples: [`examples/receive.cpp`](https://github.com/swystems/commpass/blob/main/examples/receive.cpp) has one
round. [`examples/protocols/vr_replica.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_replica.h)
keys the PREPARE_OKs by the view and the op number, and the view-change votes by the view. See
[Communication primitives and routines → `quorum`](programming-model/communication.md#quorum).

Pinned by: `ActionsLifetime.TheQuorumFiresOnceOnTheKthDistinctSender`,
`ActionsLifetime.ARepeatVoteAfterTheQuorumRunsNothing`,
`ActionsLifetime.AGreaterKeyClaimsTheEntryAndTheEvictionIsCounted`,
`ActionsLifetime.ALateVoteForASmallerKeyIsDropped`, `ActionsLifetime.AZeroThresholdOrZeroRoundsIsRefusedByCode`,
`KeyedQuorum.TheFacadeFiresOncePerRoundOverTheLoopback`.

### `ack` {#ack}

```cpp
template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
void ack(CondFunc &&condition, UpdateFunc &&update);
```

Like `receive`, then sends the frame, as the update left it, back to its sender.

- The update is required. An echo that changes nothing passes a lambda that does nothing.
- The frames of a tag with an `ack` are not takable by any routine of that tag. `frame.take()` throws `LogicError`
  (`frame-not-takable`), since the ack sends the frame back.
- `ack` needs a backend. On a single node it throws `ConfigError` (`plane-unsupported`), "Backend not initialized".

Pinned by: `RoutineTable.AFrameOfATagWithAnAckIsNotTakable`.

### `routines` {#routines}

```cpp
RoutineTable &routines();
```

The instance's routine table: what `receive`, `quorum` and `ack` register into, and the keyed quorum's counters.
`quorum_evictions()` counts the rounds a greater key displaced before they fired. `quorum_late_votes()` counts the
votes for a displaced round, which are dropped. The table is public so that a protocol or a test reads the counters;
a protocol registers through the methods above.

Pinned by: `CommpassRoutines.TheRoutineTableIsReadFromOutsideTheFacade`.

## Kernel-side routines {#kernel-side-routines}

The kernel-side routines run inside an eBPF program attached to the interface. They take a
[`meta::Condition`](programming-model/dsl.md) and `meta::Updates` instead of lambdas. See
[Programming model → Kernel-side routines](programming-model/kernel-actions.md) for the conceptual picture and
[DSL](programming-model/dsl.md) for the expression grammar.

The four registrations share these rules:

- Each claims the tag of `Payload` in the routine table before any program is generated. A routine of another payload
  type on the same tag, in user space or in the kernel, throws `ConfigError` (`payload-tag-collision`).
- Each throws `ConfigError` (`plane-unsupported`) where no kernel-side routine can run. On RDMA or an interface
  without XDP the message is "Kernel-side routines are not supported on the current backend or interface". On a
  process without the privilege it names what is missing: `CAP_NET_ADMIN` with `CAP_BPF` or `CAP_SYS_ADMIN`.
- Each throws `ConfigError` (`compiler-missing`) on a node without clang whose store lacks the routine's program.
  The message names the user-space twin, which needs no compiler. A program found in the store needs none either.
- A routine reads one `State` type across its condition and its updates. Two types throw `LogicError`
  (`bad-argument`), and so does a type no `create_state<T>` created.
- An expression that names a field of another type, or one past the payload or the state, throws `ConfigError`
  (`dsl-field`).

### `receive_kernel` {#receive_kernel}

```cpp
template<typename Payload>
backends::OffloadHandle receive_kernel(const meta::Condition &condition, const meta::Updates &updates,
                                       meta::ReceiveAction action = meta::ReceiveAction::DROP);
```

Runs `updates` in the kernel when a packet of type `Payload` passes `condition`. `action` then decides what the program
does with the packet: `DROP` by default, `RETX` sends it back to its sender, `PASS` hands it to the stack.

The registration goes through the instance's `backends::Offload`. It returns a handle that names the routine
without owning it:

- A discarded handle leaves the routine in place for the life of the instance.
- `remove()` detaches the routine and frees its dispatcher slot. After it `names_routine()` is false, and a second
  `remove()` throws `LogicError` (`stale-offload-handle`).
- The handle must not outlive its `Commpass`.

See [Kernel-side routines → Receive action](programming-model/kernel-actions.md#receive-action) and
[→ The seam and the handle](programming-model/kernel-actions.md#the-seam-and-the-handle).

```cpp
// include/backends/offload.h
class OffloadHandle {
  void remove();
  [[nodiscard]] bool names_routine() const noexcept;
  [[nodiscard]] std::size_t slot() const noexcept;
  [[nodiscard]] std::uint64_t generation() const noexcept;
};
```

### `ack_kernel` {#ack_kernel}

```cpp
template<typename Payload>
backends::OffloadHandle ack_kernel(const meta::Condition &condition, const meta::Updates &updates);
```

Equivalent to `receive_kernel<Payload>(condition, updates, meta::ReceiveAction::RETX)`. Example:
[`examples/ack_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/ack_kernel.cpp).

### `quorum_kernel` {#quorum_kernel}

```cpp
template<typename Payload>
xdp::QuorumHandle quorum_kernel(std::size_t min_quorum, const meta::Condition &condition, const meta::Updates &updates);

template<typename Payload>
xdp::QuorumHandle quorum_kernel(std::size_t min_quorum, const meta::Expression &key, const meta::Condition &condition,
                                const meta::Updates &updates, std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS);
```

The quorum in the kernel. It tracks the distinct senders whose packets pass `condition` in a round, and runs
`updates` exactly once per round, on the `min_quorum`-th distinct sender's packet. That packet passes on to the
stack, so a user-space routine of the type may see it too. Every other matching packet is dropped.

- The first form has one round, and `reset()` on the handle opens the next.
- The keyed form keeps one round per `key`, an expression over the payload, in a map of `rounds` entries. A key maps to
  entry `key % rounds`. Keys are expected to increase. A greater key claims an entry, and a smaller key is dropped.
- A sender's vote bit is the position its frame header names, so two processes on one host are two voters.
  `min_quorum` does not size the table.
- The tally is a `__u8`, so a threshold is meaningful from 1 to 255.
- A frame whose sender is not a member of the cluster casts no vote and passes to the stack.
- A threshold or a table of 0 throws `LogicError` (`bad-argument`). A `key` that names another type throws
  `ConfigError` (`dsl-field`).

The returned `xdp::QuorumHandle` offers three operations. `reset()` forgets every round. `tally(key)` reads a round,
and returns 0 when no open round holds `key`. `remove()` detaches the program and frees its slot; the handle is stale
from then on. Every operation on a stale or default-constructed handle throws `LogicError` (`stale-quorum-handle`);
`valid()` tells without throwing.

See [Kernel-side routines → `quorum_kernel`](programming-model/kernel-actions.md#quorum_kernel) and
[XDP code generation](internals/xdp-codegen.md#standard-snippets). Example:
[`examples/quorum_kernel.cpp`](https://github.com/swystems/commpass/blob/main/examples/quorum_kernel.cpp).

```cpp
// include/xdp/quorum_handle.h
class QuorumHandle {
  void reset();
  [[nodiscard]] std::uint8_t tally(std::uint64_t key = 0) const;
  void remove();
  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] std::size_t slot() const noexcept;
};
```

### `timeout_kernel` {#timeout_kernel}

```cpp
template<typename Payload>
backends::OffloadHandle timeout_kernel(std::chrono::nanoseconds timeout, const meta::Condition &condition,
                                       const meta::Updates &expiry_updates, const meta::Updates &packet_updates = meta::Updates({}),
                                       meta::ReceiveAction action = meta::ReceiveAction::DROP);
```

Absence detection in the kernel, with a `bpf_timer` at the XDP hook:

- Every packet of type `Payload` that passes `condition` re-arms the timer, after `packet_updates` ran and before
  `action` is applied.
- When `timeout` elapses with no matching packet, the kernel runs `expiry_updates` and re-arms. Continued silence
  fires once per window.
- The timer is armed at registration by a `SEC("syscall")` program the kernel runs once. A peer that never sends is
  therefore suspected after one window.
- Where the kernel refuses syscall programs, the first matching packet arms the timer instead, and the registration
  logs one WARNING.
- An arming that throws removes the routine, and the exception reaches the caller.
- `expiry_updates` may reference only shared `State` fields. A packet field throws `ConfigError`
  (`kernel-routine-shape`) at registration.

Like the other kernel-side routines it throws on RDMA, and returns the handle that removes it. See
[Kernel-side routines → `timeout_kernel`](programming-model/kernel-actions.md#timeout_kernel). Example:
[`examples/fd.cpp`](https://github.com/swystems/commpass/blob/main/examples/fd.cpp)
(`--plane xdp-timer --detect kernel-timer --probe`).

Pinned by: `TimeoutKernelShape.AnExpiryUpdateNamingAPacketFieldIsRefused`.

## Timers

See [Timers](programming-model/timers.md) for `Policy` selection guidance.

### `cron` {#cron}

```cpp
template<typename Function, typename... Args>
  requires std::invocable<Function &, Args &...>
async::TimerHandle cron(async::Duration interval, async::Policy policy, Function &&function, Args &&...args);
```

Runs `function(args...)` every `interval` on the loop thread, in deadline order with the other timers. No thread is
created per timer.

- The arguments are bound with `std::bind_front` and copied into the timer; wrap one in `std::ref` to share it.
- The timer is armed at once, and the first run comes one `interval` after the call.
- A late run rebases the next run to `now + interval`, so a cron never catches up.
- The call returns the timer's [handle](programming-model/timers.md#the-handle) by value, valid for the life of the
  instance.
- The policy sets how the loop waits while the timer is armed. A `HIGH_THROUGHPUT` cron makes it spin; `AUTO` resolves
  by the interval.
- `cron` throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's. The loop's thread is
  the first that ran or stepped it. That holds between two `step()` calls and after `run()` returned as well.

Example: [`examples/cron.cpp`](https://github.com/swystems/commpass/blob/main/examples/cron.cpp).

```cpp
// include/runtime/async/timer_handle.h
class TimerHandle {
  void arm(Duration after);                      // fires once after `after` (a timeout) or every `after` (a cron)
  void reset();                                  // the last duration again, whether or not it has fired
  void stop();                                   // disarm; the entry stays, reset() brings it back
  [[nodiscard]] bool armed() const;              // any thread
  [[nodiscard]] Duration elapsed() const;        // since the last arm or reset; any thread
  [[nodiscard]] bool valid() const noexcept;     // false for a default-constructed handle
};
```

On the loop thread a handle's operations apply at once. From another thread `arm`, `reset` and `stop` post themselves
to the loop, and `armed` and `elapsed` read the entry's atomics. A default-constructed handle names no timer. Every
operation on it but `valid()` throws `LogicError` (`stale-timer-handle`). A handle must not outlive its `Commpass`.

Pinned by: `Loop.TimersFireInDeadlineOrder`, `RunStop.CronAndTimeoutBindTheirArguments`,
`Loop.ACronRebasesWhenLateAndNeverCatchesUp`, `Loop.AHandleUsedFromAnotherThreadPostsItsOperation`,
`Loop.AHandleUsedFromAnotherThreadBetweenStepsPostsItsOperation`,
`Loop.AHandlesArmedAndElapsedReadFromAnotherThread`, `Loop.AStaleHandleThrowsByCode`.

### `timeout` {#timeout}

```cpp
template<typename Function, typename... Args>
  requires std::invocable<Function &, Args &...>
async::TimerHandle timeout(async::Duration duration, async::Policy policy, Function &&function, Args &&...args);
```

Fires `function(args...)` once, `duration` after the arming, on the loop thread. The arguments are bound like those of
`cron`.

- The timer is armed at once. The call returns the [handle](programming-model/timers.md#the-handle) by value, valid
  for the life of the instance however many timers are registered after it.
- `reset()` re-arms the timer with the same duration, whether or not it has fired. `arm(after)` re-arms it with
  another, and `stop()` disarms it. The three are usable from any thread.
- `timeout` throws `LogicError` (`off-loop-thread`) from a thread other than the loop's, as `cron` does.

Example: [`examples/timeout.cpp`](https://github.com/swystems/commpass/blob/main/examples/timeout.cpp).

Pinned by: `Loop.ATimeoutRunsOnceAndResetRunsItAgain`.

### `step` {#step}

```cpp
bool step(std::optional<async::Duration> timeout = std::nullopt);
```

Runs one iteration of the instance's loop: the posted tasks, the due timers, then up to eight frames dispatched to
the routines. When nothing happened, it waits for the nearest deadline, `timeout` or an event. It returns whether it
did anything. A program that drives its own loop calls `step` instead of `run()`, as `pingpong` does. The register
engine's blocking `await` steps the loop this way.

`step` throws:

- `LogicError` (`reentrant-step`) from inside a routine, a timer body or a posted task.
- `LogicError` (`off-loop-thread`) from a thread other than the loop's. The loop thread is the first thread that ran
  or stepped the loop, for the life of the instance. The throw therefore also comes between two `step()` calls, and
  after `run()` returned.

See [Timers → The loop](programming-model/timers.md#the-loop).

Pinned by: `Loop.StepReturnsFalseWhenIdleAndTrueForAPostedTask`, `RegisterBatch.AwaitDrivesTheLoop`,
`Loop.StepInsideARoutineIsRefusedByCode`, `Loop.StepFromAnotherThreadWhileRunningIsRefusedByCode`,
`Loop.AHandleUsedFromAnotherThreadBetweenStepsPostsItsOperation`.

### `post` {#post}

```cpp
void post(std::function<void()> task);
```

Runs `task` on the loop thread at the start of its next iteration, from any thread. It is the one way to hand the
loop work from another thread, a send for instance. The task must not block the loop. After `stop()` the task is
dropped and counted.

Pinned by: `Loop.APostFromAnotherThreadRunsOnTheLoopThread`, `Loop.APostAfterStopIsDroppedAndCounted`.

## Registers

### `create_register<T>` {#create_register}

```cpp
template<typename T>
registers::Register<T> create_register(const std::string &name, const registers::RegisterOptions &options = {});
```

Creates a replicated **raw register**: one independent slot per **replica**, plus the read, write and
compare-and-swap primitives, each acting on **one** slot. The replicas are the cluster's `system::Role::MEMBER`
nodes. A `system::Role::CLIENT` node creates the register like every other node and issues the same operations. It
hosts no slot, never serves, and owns no rank; see
[Registers → Membership roles](programming-model/registers.md#membership-roles).

The register is a building block, **not** a shared variable. It makes no consistency promise. Every operation names the
replica it acts on, and the replicas can and will disagree. It guarantees two things:

- Each operation runs exactly once at the replica it names. A retransmission is replayed from that replica's reply
  cache.
- A rank names the same node everywhere.

Building a linearizable register on top is the caller's job. The ABD reference implementation is
[`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h).

The value type `T`:

- `T` must be trivially copyable, default-constructible and at most `registers::MAX_VALUE_SIZE` (1024) bytes.
- `T` must have unique object representations, `std::has_unique_object_representations_v<T>`: no padding bits.
- All four requirements are `static_assert`s on `registers::Register<T>`.
- `cas` adds a fifth, `sizeof(T) <= 512`, since it carries `expected` and `desired` in one packet.
- `cas` is representation equality, byte for byte.

When and how to create:

- Call it between `init` and `run`.
- The register's id on the wire is the hash of its name. The message plane therefore pairs registers by name,
  whatever the creation order.
- The one-sided registers must still be created in the same order on every node, because the one-sided word index is
  consumed in creation order.

The plane is `registers::Plane::AUTO` by default: the one-sided plane when every gate holds, the message plane
otherwise. The gates are an 8-byte value, a backend with the plane, atomics on the local device, and a word left on
the plane every replica advertised. The choice is logged once at INFO with the gate that decided it, and
`Register<T>::plane()` reads it back. See [Registers → The two planes](programming-model/registers.md#the-two-planes).

`create_register` throws:

- `ConfigError` (`register-config`) on a duplicate name, on an unsupported value size, on more than 64 members, and on
  an empty replica set. The last message reads "a register needs at least one replica in the cluster". A cluster of
  only CLIENT-role nodes has nobody to host a slot.
- `ConfigError` (`register-config`) on a retransmission option out of its range, whatever the plane; the message
  names the values. See [`RegisterOptions`](#register-options).
- `ConfigError` (`register-tag-collision`) on a second name whose hash collides with an existing one.
- With an explicit `registers::Plane::ONE_SIDED` the cluster cannot satisfy, the code of the first gate that fails.
  That is `ConfigError` (`plane-unsupported`) when the plane is missing, and `ConfigError` (`register-config`) when
  the register breaks a rule.

A batch may also fail on what creation could not see. When its request reaches a replica that holds a register of
another size or plane under the same id, the batch fails with `ConfigError` (`register-mismatch`) at its first round.

Pinned by: `RegisterId.IsTheHashOfTheName`, `RegisterPlane.AutoTakesTheMessagePlaneWithoutRdma`,
`RegisterRole.EmptyReplicaSetThrowsAtCreate`, `RegisterCollision.TwoNamesWithOneHashAreRefusedAtCreate`,
`RegisterPlane.AnExplicitOneSidedPlaneStillThrowsItsGate`, `RegisterPlane.TheGateNamesTheFirstFailure`,
`RegisterMismatch.AReplicaWithAnotherSizeFailsTheBatchByCode`.

#### The handle: `registers::Register<T>` {#register-handle}

The returned handle is copyable and cheap:

```cpp
// include/runtime/registers/register.h
[[nodiscard]] std::size_t replicas() const;       // the MEMBER-role nodes; ranks are [0, this)
[[nodiscard]] Plane plane() const;                // MESSAGE or ONE_SIDED: what AUTO resolved to
[[nodiscard]] std::size_t self() const;           // this node's REPLICA rank; throws LogicError (register-use) on a CLIENT
[[nodiscard]] std::uint16_t wid() const;          // this node's writer id; defined on every node

[[nodiscard]] Batch<T> batch();                   // one fan-out; see below

[[nodiscard]] T read(std::size_t rank);                                                    // blocking
[[nodiscard]] std::optional<T> read(std::size_t rank, std::chrono::milliseconds timeout);  // nullopt on expiry
void write(std::size_t rank, const T &value);                                              // blocking
bool write(std::size_t rank, const T &value, std::chrono::milliseconds timeout);           // false on expiry
[[nodiscard]] T cas(std::size_t rank, const T &expected, const T &desired);
[[nodiscard]] std::optional<T> cas(std::size_t rank, const T &expected, const T &desired,
                                   std::chrono::milliseconds timeout);
```

- `cas` returns the bytes observed **before** any swap, equal to `expected` iff it swapped. A failed compare is a
  *success*, not a `nullopt`.
- The compare is **representation equality**: every byte of `expected` against every byte of the replica's slot,
  the whole word on the NIC. The unique-representations requirement on `T` makes that well-defined.
- The single-rank calls are `batch()`, one operation, then `await(1)`.
- `self()` is this node's **replica** rank, a valid `rank` argument. On a `system::Role::CLIENT` node, which
  hosts no slot, it throws `LogicError` (`register-use`), "this node is not a replica".
- `wid()` is this node's **member** rank: its position in the cluster-wide `(IP, port)` sort over *all* nodes,
  any role. It exists on every node and is unique in the cluster. Mint algorithm tags from `wid()`, never from
  `self()`. It is not a `rank` argument.

A `registers::Register<T>` may be constructed **by hand** over an existing id; `create_register<T>` always passes
`sizeof(T)`. The hand-built one throws `LogicError` (`register-use`), "register handle type size mismatch", when
`T` is not the size the register was created with. A handle of the wrong size would over-read or under-fill every
result slot. An id that names no register throws the same code.

Pinned by: `RegisterRole.LocalClientSelfThrowsWidWorks`, `RegisterRole.MemberOrderSortsByIpPortTuple`,
`RegisterBatch.MisSizedRegisterHandleThrows`.

#### The batch: `registers::Batch<T>` {#register-batch}

`batch()` opens one fan-out over the register. One batch may be open per register, and an instance holds at most 64
open batches, the bound `Engine::MAX_BATCHES_IN_FLIGHT`. That is one each on up to 64 registers.

- `batch()` throws `LogicError` (`register-use`) while a batch on this register is open. A replica's exactly-once
  entry is per (client, register) and holds the newest operation. A second batch would turn a lost reply into a
  stale duplicate. A batch on a second register runs alongside the first.
- `batch()` throws `LogicError` (`batch-state`) when 64 batches are open.

A `registers::Batch<T>` takes at most one operation per rank, then exactly one await, blocking or asynchronous.
Nothing reaches the wire before that await.

```cpp
// include/runtime/registers/register.h
void read(std::size_t rank);
void write(std::size_t rank, const T &value);
void cas(std::size_t rank, const T &expected, const T &desired);
bool await(std::size_t successes);                                      // true; steps the loop while it waits
bool await(std::size_t successes, std::chrono::milliseconds timeout);   // false on expiry
void await_async(std::size_t successes, std::function<void(bool)> on_complete,
                 std::optional<std::chrono::milliseconds> timeout = std::nullopt);   // on_complete on the loop thread
[[nodiscard]] bool ok(std::size_t rank) const;                          // that rank succeeded
[[nodiscard]] T value(std::size_t rank) const;                          // its result
```

The await:

- It issues every queued operation before anything can complete, even when `successes` is already met. It completes
  at the `successes`-th answer, on both planes.
- A `successes` above the number of operations queued throws `LogicError` (`batch-state`), and the refusal closes the
  batch.
- The blocking `await` steps the instance's loop while it waits, so the node keeps serving. From inside a
  routine, a timer body or a posted task it throws `LogicError` (`reentrant-step`). `await_async` is the form for
  that place; its callback runs on the loop thread.
- The blocking `await` throws `ConfigError` (`register-mismatch`) when a replica holds a register of another size
  or plane under the same id.
- It throws `EnvironmentError` (`peer-unreachable`) when a replica the batch cannot do without is marked unreachable.
  On the one-sided plane it throws the same code when every post completed and fewer than `successes` succeeded.
- `await_async` reports those failures as `on_complete(false)`.
- Every operation is issued on the loop thread.

The results:

- `ok(rank)` is false for a replica that did not answer in time, never for a failed compare.
- Results stay readable as long as the handle lives; its destructor ends the batch.
- A batch destroyed before its await is abandoned; one destroyed while it waits stops waiting. On the one-sided plane
  its posts are left in flight and recycled by the backend's drain.

The handle is move-only and tied to the batch it opened. Queueing or awaiting through a handle whose batch is over
throws `LogicError` (`batch-state`). So does *any* call on a moved-from handle: "register batch handle is stale". See
[a stale handle cannot reach another batch](programming-model/registers.md#a-stale-handle-cannot-reach-another-batch)
and [Registers](programming-model/registers.md).

Pinned by: `RegisterBatch.ASecondBatchOnOneRegisterIsRefusedByCode`, `RegisterBatch.TwoBatchesInFlightCompleteIndependently`,
`RegisterBatch.AwaitIssuesEveryQueuedRemoteOp`, `RegisterBatch.AwaitBeyondQueuedOpsThrows`,
`RegisterBatch.AnAwaitInsideARoutineIsRefusedByCode`, `RegisterBatch.OnCompleteRunsOnTheLoopThreadAtTheKthSuccess`,
`RegisterBatch.AnUnreachableReplicaFailsTheBatchAtIssue`, `RegisterBatch.AnAbandonedBatchStopsItsTimersAndDropsItsLateReply`,
`RegisterBatch.StaleBatchHandleThrows`, `RegisterBatch.MovedFromBatchHandleIsInert`.

#### `registers::RegisterOptions` {#register-options}

```cpp
// include/runtime/registers/core.h
struct RegisterOptions {
  Plane plane = Plane::AUTO;                                             // AUTO (the default) | MESSAGE | ONE_SIDED
  std::chrono::microseconds retransmit_floor{DEFAULT_RETRANSMIT_FLOOR};  // message plane: the resend interval's floor (200 us)
  std::chrono::milliseconds retransmit{DEFAULT_RETRANSMIT};              // message plane: the interval's ceiling and first value (5 ms)
  std::size_t give_up_after{DEFAULT_GIVE_UP_AFTER};                      // message plane: ceilings of silence before a replica is given up (200: 1 s)
};
```

The planes:

- `Plane::AUTO` resolves at creation to the one-sided plane when every gate holds and to the message plane
  otherwise; `Register<T>::plane()` says which.
- `Plane::MESSAGE` serves every operation from the replica's receive loop and works on every backend.
- `Plane::ONE_SIDED` serves one 8-byte word from the replica's NIC. It **throws at creation** when it is
  unavailable, and the message names the requirement that failed. The code is `ConfigError` (`plane-unsupported`)
  when this instance has no plane, `ConfigError` (`register-config`) when the register breaks a rule.

To ask the gates yourself:

```cpp
[[nodiscard]] std::size_t cluster_size() const noexcept;   // nodes, self included, whatever their Role
[[nodiscard]] bool one_sided_supported();                  // RDMA + atomics locally and on every REPLICA peer
[[nodiscard]] std::size_t one_sided_words_left();          // further one-sided registers this cluster can host
```

- `one_sided_supported()` is true with an RDMA backend, a local device serving atomics, and every REPLICA peer
  advertising a non-empty atomic plane. A CLIENT-role peer advertises 0 and does not veto.
- `one_sided_words_left()` is the smallest atomic plane any REPLICA advertised, minus the words already handed out.
  It is 0 when one-sided registers are unsupported.
- Both construct the register engine on first use. They throw `ConfigError` (`register-config`) on a cluster of more
  than 64 members.

The three retransmission fields apply to the message plane only:

- The interval is measured from the replicas' round trips and clamped between the floor and the ceiling.
- It is the ceiling before the first sample, and doubles at every retransmission of a batch up to the ceiling.
- A replica silent for `give_up_after` ceilings, with no frame from it across batches, is given up and marked
  unreachable. A batch that needs it then fails, and the blocking `await` throws `EnvironmentError`
  (`peer-unreachable`).
- The next frame from a given-up replica takes it back.

`create_register` checks the three whatever the plane the register takes, and throws `ConfigError`
(`register-config`) on a value out of its range:

- `retransmit_floor` and `retransmit` are positive. The interval is the period of one of the loop's crons, and the
  loop cannot run a cron of period zero.
- `retransmit_floor` is at most `retransmit`, and the interval is clamped between the two.
- `give_up_after × retransmit` fits in nanoseconds, the unit the give-up bound is counted in. A `give_up_after` of
  zero is accepted and leaves no bound on the silence.

Pinned by: `RegisterOptions.AFloorAboveTheCeilingIsRefused`, `RegisterOptions.ACeilingThatIsNotPositiveIsRefused`,
`RegisterOptions.AFloorThatIsNotPositiveIsRefused`, `RegisterOptions.AGiveUpBoundThatOverflowsIsRefused`,
`RegisterOptions.ZeroCeilingsOfSilenceAndTheDefaultsAreAccepted`.

The requirement list is in [The two planes](programming-model/registers.md#the-two-planes), the liveness rules in
[Failure semantics](programming-model/registers.md#failure-semantics).

Pinned by: `RegisterBatch.TheRetransmitIntervalFollowsTheMeasuredRoundTrip`,
`RegisterBatch.BeforeASampleTheIntervalIsTheCeiling`, `RegisterBatch.RetransmissionsBackOffToTheCeiling`,
`RegisterBatch.AReplicaThatNeverAnswersIsGivenUpAfterTheBound`, `RegisterBatch.AFrameFromAGivenUpReplicaTakesItBack`.

### `registers::Deadline` {#deadline}

```cpp
#include "runtime/registers/deadline.h"                          // header-only

static constexpr std::chrono::milliseconds MIN_WAIT{1};          // the floor remaining() clamps to
Deadline();                                                      // unbounded
explicit Deadline(std::optional<std::chrono::milliseconds> timeout);   // nullopt: unbounded
[[nodiscard]] bool bounded() const;
[[nodiscard]] bool expired() const;                              // false when unbounded
[[nodiscard]] std::chrono::milliseconds remaining() const;       // the remainder, clamped to >= MIN_WAIT; needs bounded()
template<typename B> bool await(B &batch, std::size_t successes) const;
```

One budget for a whole operation of a **multi-round** algorithm. Build it once from the caller's timeout, test
`expired()` between rounds, and issue each round's wait through `await`:

- `await` picks `batch.await(successes)` when the deadline is unbounded and `batch.await(successes, remaining())`
  otherwise.
- `remaining()` is clamped to `MIN_WAIT` on purpose. A spent budget must not become a nonpositive duration, and the
  unbounded overload would block forever.
- `await` is duck-typed: any type with the two `await` overloads of `Batch` works.

Used by [`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h)
and its two single-plane siblings; see
[Building algorithms on top](programming-model/registers.md#building-algorithms-on-top).

Pinned by: `DeadlineBudget.UnboundedAwaitUsesTheNoDurationOverload`,
`DeadlineBudget.BoundedAwaitForwardsThePositiveRemainder`, `DeadlineBudget.ExpiredAwaitStillUsesTheDurationOverload`.

## State

### `create_state<T>` {#create_state}

```cpp
template<typename T, typename... Args>
  requires is_state_v<T>
std::shared_ptr<T> create_state(Args &&...args);
```

Allocates a `T` in plain, page-aligned memory owned by the instance, and returns a handle to it.

- `T` must derive from `commpass::State` and be standard-layout, which is `is_state_v<T>`.
- One state per type: a second `create_state<T>` of the same `T` throws `LogicError` (`bad-argument`). Several types
  coexist.
- It throws `EnvironmentError` (`allocation`) when the pages cannot be mapped.
- The first kernel-side routine whose condition or updates name members of `T` creates the state's eBPF map: a
  one-entry mmapable array of `sizeof(T)` bytes. The bytes move into the map under the same address. The handle stays
  valid, and the kernel and user space share the bytes from then on.
- A program without kernel-side routines never creates a map and needs no `CAP_BPF`.
- The handle may outlive the instance. The memory lives while the instance or any handle does, and the last owner
  runs `~T` and unmaps.

See [Shared state](programming-model/state.md).

Pinned by: `State.ACreatedStateIsPlainMemory`, `State.StatesOfTwoTypesCoexistAndASecondOfOneTypeIsRefusedByCode`,
`State.TheHandleOutlivesTheInstance`.

## Lifecycle

### `config_options` {#config_options}

```cpp
Commpass &config_options(const system::SystemConfiguration &configuration);
[[nodiscard]] const system::SystemConfiguration &system_configuration() const noexcept;
```

Sets the system configuration that `run()` applies. Call it after `init` and before `run()`. `queues` is fixed at
`init`, where the backend bound its queues, and must be given back unchanged.

- It throws `LogicError` (`config-after-run`) after `run()`.
- It throws `ConfigError` (`queues`) when `queues` differs from the list `init` had.

`system_configuration()` returns the configuration in force: `Options::system`, or the last `config_options`.

Pinned by: `Configuration.OptionsSystemIsTheConfigurationInForceUntilConfigOptions`,
`Configuration.ConfigOptionsAfterRunIsRefusedByCode`, `Configuration.QueuesAfterInitAreRefusedByCode`.

### `run` {#run}

```cpp
void run();
```

Runs the prologue once per instance, then the loop. It returns once `stop()` has been called.

The prologue, in order:

1. The placement is constructed from the configuration in force and applied. With a level other than `NONE`, the
   instance's cores go to the commpass cgroup, and this thread, the loop's, is pinned to the first.
2. The configured queue's interrupt is placed when the configuration names one queue. Under `HIGH_PERFORMANCE` the
   data NIC's other vectors are moved off the cores.
3. The cores' power state is held under `HIGH_THROUGHPUT`.
4. The loop takes `power_level` as the floor under its idle wait.

A prologue that throws undoes what it applied, and the instance stays reconfigurable: `config_options` again, then
`run()`.

The loop:

- Every routine, timer body and posted task runs on this thread, in turn. [`step`](#step) describes one iteration.
- An instance created without peers has no backend. Its loop runs the timers and waits on its wake descriptor.
- `run()` returns once `stop()` has been called, after the tasks posted before it.
- A later `run()` after `stop()` returns at once and places nothing twice.
- What a routine, a timer body, a posted task or the backend throws leaves the loop stopped and propagates.

However `run()` leaves, by a return or an exception, the backend's counters are logged once. The line is a
WARNING when the backend counted any of these, a DEBUG line otherwise:

- a send dropped, a send completion failed, or a receive in error;
- a peer marked unreachable;
- on AF_XDP, a TX wake-up the kernel refused or a fill-ring wake-up sent;
- a slot still held, or a slot released off the loop thread.

`run` throws, besides what the loop propagates:

- `ConfigError` (`isolation-in-use`) when another instance of this process holds the isolation.
- `EnvironmentError` (`too-few-cores`) when the level is `HIGH_PERFORMANCE` on a host with fewer than four cores.
- `ConfigError` (`isolation`) when an explicit `cores` names a core the host lacks, or a boot-isolated one under
  `IGNORE`.
- `EnvironmentError` (`isolation`) when no core qualifies, when `REQUIRE` finds no boot-isolated core, when the CPUs
  cannot be read, or when the affinity call is refused.
- `EnvironmentError` (`cgroup-write`) when a cgroup cannot be created, attached or written.
- `LogicError` (`reentrant-step`) when called from inside a routine, a timer body or a posted task.
- `LogicError` (`off-loop-thread`) when called from a thread other than the loop's.

See [Programming model → Lifecycle → Run](programming-model/lifecycle.md#run) and
[Internals → CPU & isolation](internals/isolation.md).

Pinned by: `RunStop.CronStopsASingleNodeRun`, `CommpassRun.TheCountersAreLoggedWhenRunThrowsToo`,
`Configuration.AFailedPrologueLeavesTheInstanceReconfigurable`.

### `stop` {#stop}

```cpp
void stop() noexcept;
```

Asks `run()` to return.

- It is thread-safe, async-signal-safe (an atomic store and an `eventfd` write) and idempotent.
- It is a no-op on a moved-from instance.
- A blocked loop is woken at once; a spinning one sees the flag on its next check.
- A `stop()` before `run()` makes `run()` return at once.

Once `run()` has returned the instance can be destroyed. The destructor destroys the register engine, the loop and the
backend, and releases its share of the interface's XDP program. It then restores the power state, the
interrupts and the cgroups. See
[Programming model → Lifecycle → Stopping](programming-model/lifecycle.md#stopping).

Pinned by: `RunStop.StopOnAMovedFromInstanceIsANoOp`, `RunStop.StopFromAnotherThreadWakesABlockedUdpRun`,
`RunStop.StopBeforeRunReturnsAtOnce`.

## Accessors

```cpp
[[nodiscard]] system::LocalSystem &local_system() noexcept;    // this node; a const overload too
[[nodiscard]] system::Cluster &cluster() noexcept;             // this node and the peers by position; a const overload too
[[nodiscard]] backends::Backend &backend();                    // the backend the registry chose; a const overload too
[[nodiscard]] backends::Kind backend_kind() const noexcept;    // the kind the registry chose at init; UDP on a single node
[[nodiscard]] backends::RemoteMemory &remote_memory();         // the passive slots
[[nodiscard]] backends::OneSided &one_sided();                 // the word plane
[[nodiscard]] xdp::Dispatcher &xdp_dispatcher();               // the interface's one XDP program, attached on first call
[[nodiscard]] bool is_kernel_action_supported();               // whether kernel-side routines can be registered here
```

- `local_system()` and `cluster()` are stable for the life of the instance.
- `backend()` throws `ConfigError` (`plane-unsupported`), "Backend not initialized", on a single-node instance.
- `backend_kind()` does not throw on a single node. It returns `backends::Kind::UDP` there, the field's default,
  although the instance has no backend.
- `remote_memory()` and `one_sided()` throw `ConfigError` (`plane-unsupported`) when the backend has no such
  capability. The messages are "the <kind> backend has no remote memory (passive slots)" and "the <kind> backend has
  no one-sided plane". On a single node they throw as `backend()` does.
- `xdp_dispatcher()` attaches the dispatcher that the kernel-side routines and the AF_XDP socket attach into. A
  UDP-only program that registers no kernel-side routine never attaches it. It throws `EnvironmentError`
  (`xdp-attach`) when the probe or the attach is refused, and `EnvironmentError` (`xdp-setup`) when the dispatcher
  cannot be loaded.
- `is_kernel_action_supported()` is false on RDMA, on a process without the privilege to attach XDP programs and on an
  interface without XDP. The XDP probe runs on the first call if no decision needed it before. For a process without
  the privilege the call returns false before reaching the probe. It throws `EnvironmentError` (`xdp-attach`) when
  another program holds the interface for the whole probe window.

`cluster()` is the peer registry: `self()`, `size()`, `peers()`, `position(name)`, `peer_entry(position)`,
`remote(position)`, `find_remote(position)`, `remote(name)`, `discovered_position(ip, port)` and `remotes()`.

- `remote(position)` throws `LogicError` (`unknown-position`) for self, a position outside the cluster or one not
  discovered yet. `find_remote` returns `nullptr` in the same cases.
- A peer's failure is a state on it. `remote(p).reachable()` starts `true`. An RDMA completion that names the peer dead
  clears it. So does the application through `remote(p).set_reachable(false)`, a failure detector's hook, from any
  thread.
- The register engine reads the flag and immediately fails any batch that still needs the peer. See
  [Cluster → reachable](internals/cluster.md#reachable) and
  [Registers → Failure semantics](programming-model/registers.md#failure-semantics).

`backend()` exposes the [sends](#sends) and the rest of the backend contract:

- `poll(max, sink)` with the rest of the [receive contract](internals/backends.md#receive-contract).
- The capability accessors `multicast()`, `remote_memory()`, `one_sided()` and `offload()`, which return an object or
  null. The facade's `remote_memory()` and `one_sided()` throw instead.
- `stats()`, the counters of the conditions the backend met and survived; see
  [Backends → Conditions and the counters](programming-model/backends.md#conditions-and-the-counters).
- `held_slots()`, the receive slots that routines still hold.

See [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h) and
[Reference → Support matrix](reference/support-matrix.md).

Pinned by: `BackendCapabilities.TheFacadeNamesTheMissingPlane`.
