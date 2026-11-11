# Communication primitives and routines

!!! info "Source of truth"
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h)
    (the registration methods).
    [`include/runtime/actions/routine_table.h`](https://github.com/swystems/commpass/blob/main/include/runtime/actions/routine_table.h)
    (the routine table).
    [`include/meta/lambda.h`](https://github.com/swystems/commpass/blob/main/include/meta/lambda.h)
    (the lambda concepts), and the per-routine implementations under
    `include/runtime/actions/`.

The user-space communication layer has two parts. The **communication
primitives** are `send` and `multicast`, imperative calls on the
[backend](backends.md) from any callback, and [`receive`](#receive), a
condition and an update over a payload type. The **routines** capture the
recurring patterns of coordination protocols: [`ack`](#ack) replies to the
sender, [`quorum`](#quorum) fires when the k-th distinct sender matched. All
three registrations take typed C++ lambdas on a `Commpass` instance. The loop
dispatches every received frame to the registrations for the frame's **payload
type**, which the tag in the frame header names. Each matching registration
executes its update **synchronously** on the loop thread (the note further
down). For the kernel-side forms, see [Kernel-side routines](kernel-actions.md);
for the loop's iteration, function by function,
[The loop, step by step](../internals/loop-walkthrough.md).

## Lambda signatures

Both the condition and the update take the sender's position (`net::Position`)
and the typed payload. The record behind a position is
`instance.cluster().remote(from)`, looked up only when a name or an address is
wanted. From
[`include/meta/lambda.h`](https://github.com/swystems/commpass/blob/main/include/meta/lambda.h):

```cpp
template<typename Param>
using ConditionSignature = bool(net::Position, const Param &);

template<typename Param>
using UpdateSignature = void(net::Position, Param &);
template<typename Param>
using UpdateWithFrameSignature = void(net::Position, Param &, net::Frame<> &);   // the frame as a third parameter

template<typename Param>
using KeySignature = std::uint64_t(const Param &);   // a keyed quorum's round key
```

Compile-time concepts gate the templates:

```cpp
template<typename Func, typename Param>
concept is_condition = has_signature<Func, ConditionSignature<Param>>::value
                    || utils::is_bool_v<Func>;

template<typename Func, typename Param>
concept is_update    = has_signature<Func, UpdateSignature<Param>>::value
                    || has_signature<Func, UpdateWithFrameSignature<Param>>::value;
template<typename Func, typename Param>
concept takes_frame  = has_signature<Func, UpdateWithFrameSignature<Param>>::value;
template<typename Func, typename Param>
concept round_key    = has_signature<Func, KeySignature<Param>>::value;
```

An update may declare the frame as its third parameter. It then gets the
`net::Frame<>` the payload rode in on, beside the typed payload, and may
**take** it. `frame.take()` returns a `net::Held` that keeps the slot past the
callback; the slot is released when the `Held` dies on the loop thread
([Network types → Frame](../internals/net.md#frame)). `receive` and `quorum`
accept the form and their frames are takable. `ack` accepts it too, but the
frames of a tag with an `ack` are not takable, since the ack re-sends them. On
AF_XDP the TX ring then owns the frame. `take()` on such a frame throws
`LogicError` (`frame-not-takable`). There are no new routine names. The form is
told from the two-parameter one at compile time (`takes_frame`), and the
two-parameter form pays nothing for it.
`RoutineTable.AThreeParameterUpdateReceivesTheFrame` and
`RoutineTable.AFrameOfATagWithAnAckIsNotTakable` pin the two.

`utils::is_bool_v<Func>` accepts `bool` and `std::integral_constant<bool, …>`,
so `std::true_type{}` is an "always match" condition without a no-op lambda.

!!! note "Callable ownership"
    The condition and update callables are **moved or copied into the routine**
    at registration (`Routine` init-captures them into its wrappers). Passing
    temporary lambdas, the usual call shape, is therefore safe. Captured state
    must still outlive the routine itself. Capture by value, or through a
    `shared_ptr`, anything that can die before `run()` ends. `examples/fd.cpp`
    keeps its state in `shared_ptr`s owned by the object its lambdas capture;
    `ActionsLifetime.ReceiveCopiesTemporaryCallables` in
    `tests/unit/runtime/actions_lifetime_test.cpp` pins the copy.

!!! tip "Always match"
    `instance.receive<P>(std::true_type{}, fn);` is the shorthand for "run `fn`
    on every frame of type `P`".

!!! note "Short frames are ignored"
    A typed routine never sees a frame smaller than its headers plus
    `sizeof(Payload)`. The condition does not match and the update does not
    run, an "always match" condition included. A cluster carries frames from
    several subsystems at once: another protocol's traffic, the 24-byte header
    of a register message. Every backend hands the routine table exactly the
    bytes the frame header names, so reading a short frame as `Payload` would
    be an out-of-range read rather than a missed packet. The gate is the
    routine table's, once per frame per tag before any routine's callable; such
    frames are counted in `RoutineTable::dropped_short()`.
    `RoutineTable.AShortFrameOfTheRightTagDoesNotRunTheRoutine` and
    `ActionsLifetime.ShortFramesDoNotEnterAConstantConditionQuorumTally` pin
    it.

## `receive`

```cpp
template<typename Payload,
         meta::is_condition<Payload> CondFunc,
         meta::is_update<Payload>    UpdateFunc>
void receive(CondFunc &&condition, UpdateFunc &&update);
```

Runs `update(sender, payload)` for every received frame of `Payload` whose
`condition(sender, payload)` is true.

```cpp
struct Heartbeat { uint64_t seq; };

instance.receive<Heartbeat>(
    [](net::Position from, const Heartbeat &hb) {
      return hb.seq > 0;
    },
    [](net::Position from, Heartbeat &hb) {
      // app-specific bookkeeping
    });
```

## Routines

The two registrations that carry semantics beyond `receive`. Both check a
matching payload as `receive` does.

### `quorum`

```cpp
template<typename Payload,
         meta::is_condition<Payload> CondFunc,
         meta::is_update<Payload>    UpdateFunc>
void quorum(std::size_t min_quorum,
            CondFunc &&condition,
            UpdateFunc &&update);

template<typename Payload,
         meta::round_key<Payload>    KeyFunc,
         meta::is_condition<Payload> CondFunc,
         meta::is_update<Payload>    UpdateFunc>
void quorum(std::size_t min_quorum,
            KeyFunc &&key,
            CondFunc &&condition,
            UpdateFunc &&update,
            std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS);
```

Tallies the distinct senders whose frame matched `condition`, one vote per
cluster position, and runs `update` exactly once, on the frame that brings the
tally to `min_quorum`. Later frames, repeat votes included, run nothing. The
first form has one round and fires once per registration. The second keeps one
round per **key**, a value `key` reads from the payload
(`std::uint64_t(const Payload &)`: an op number, a view), so one registration
serves every instance of the pattern. The VR primary tallies its `PREPARE_OK`s
keyed by view and op number this way, the view in the high bits
(`prepare_ok_key` in
[`examples/protocols/vr_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_core.h)).
A later view's key claims the entry, so a re-issued op number meets no stale
votes. Its view change tallies by view
([`examples/protocols/vr_replica.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_replica.h)).
A threshold of 0, or a table of 0 rounds, throws `LogicError` (`bad-argument`).
A threshold above the positions of the cluster is accepted and never fires,
which a WARNING says once.
`ActionsLifetime.TheQuorumFiresOnceOnTheKthDistinctSender`,
`ActionsLifetime.ARepeatVoteAfterTheQuorumRunsNothing` and
`ActionsLifetime.AZeroThresholdOrZeroRoundsIsRefusedByCode` pin these.

The example
[`examples/receive.cpp`](https://github.com/swystems/commpass/blob/main/examples/receive.cpp)
sets up a three-node cluster. The first peer registers a quorum of two and
fires its update once the other two peers have each sent a `Message`.

```cpp
instance.quorum<Message>(2, std::true_type{}, [&](net::Position, Message &message) {
  std::cout << "Received packet with a=" << message.sender << " and b=" << message.value << '\n';
  reached = true;
});
```

!!! note "Keys increase"
    The rounds are a direct-mapped table of `rounds` entries, a key's entry
    `key % rounds`
    ([`actions::Quorum::execute`](https://github.com/swystems/commpass/blob/main/include/runtime/actions/quorum.h)).
    A frame whose key is **greater** than its entry's claims the entry. The
    round it displaces is forgotten, and counted in
    `routines().quorum_evictions()` when it had not fired. The routine table of
    the instance is public for the reading ([`routines`](../api.md#routines)).
    Size `rounds` to the rounds the protocol keeps in flight. VR passes its
    window, 4096, and the default is `actions::Quorum::DEFAULT_ROUNDS`, 64. A
    frame whose key is **smaller** than its entry's is a late vote for a
    displaced round. It is dropped and counted in
    `routines().quorum_late_votes()`. A round that fired runs nothing more for
    its key, so a retransmitted vote is harmless and the update need not be
    idempotent. The kernel-side form follows the same rule:
    [`quorum_kernel`](kernel-actions.md#quorum_kernel).
    `ActionsLifetime.AGreaterKeyClaimsTheEntryAndTheEvictionIsCounted` and
    `ActionsLifetime.ALateVoteForASmallerKeyIsDropped` pin it.

!!! info "Who counts as a distinct sender"
    The tally is one bit per cluster position, indexed by the sender's
    [position](../internals/cluster.md#positions-the-one-per-remote-key), the
    key the framework uses everywhere (`RemoteSystem::position()`). "Already in
    the tally" therefore means *this peer*. A matching frame from a sender
    with no position in the tally, unknown or past its size, is **dropped**
    without entering it. `execute` runs inside the loop's poll, which has no
    catch, so nothing throws there.

### `ack`

```cpp
template<typename Payload,
         meta::is_condition<Payload> CondFunc,
         meta::is_update<Payload>    UpdateFunc>
void ack(CondFunc &&condition,
         UpdateFunc &&update);
```

Like `receive`, then sends the *post-update* frame back to the sender. VR
backups answer a `PREPARE` this way. The update accepts the op and turns the
frame into the `PREPARE_OK` the routine sends back to the primary
(`turn_into_ok` in
[`examples/protocols/vr_replica.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_replica.h)).
Because the ack re-sends the frame, the frames of a tag that has an `ack` are
not takable by any routine of the tag. The routine table marks them before the
dispatch; a `receive`'s `frame.take()` on one throws `frame-not-takable`. A
protocol that wants to keep what it acknowledges copies the payload, or
receives on a tag without an ack.

The update is required. `ack` declares no default for it, so a one-argument
call does not compile. An echo that changes nothing passes a lambda that does
nothing, as `examples/primitives.cpp` does:

```cpp
instance.ack<Payload>(std::true_type{}, [](net::Position, Payload &) {});
```

The re-send goes through the backend of the instance, the one the rest of the
program is configured for. There is no separate ack channel.

## Dispatch order

`RoutineTable::execute` (in
[`include/runtime/actions/routine_table.h`](https://github.com/swystems/commpass/blob/main/include/runtime/actions/routine_table.h))
looks the tag of the frame up. The bucket of the last frame is cached, and
another tag costs one hash lookup. It runs the routines registered for that
payload type in this order:

1. All `receive`s of the type.
2. All `quorum`s of the type.
3. All `ack`s of the type.

Within each kind, routines run in registration order. All matching updates
run; the table does not short-circuit on the first match. A frame whose tag
has no routine (a type nobody registered, another protocol's traffic) is
dropped and counted (`RoutineTable::dropped_unknown_tag`). A kernel-side
routine's type holds its tag too, so its frames that reach user space are
ignored without being counted. Two payload types whose names hash to one tag
are refused at registration, the kernel-side routines' included
(`ConfigError`, `payload-tag-collision`); pin one with a `meta::payload_tag<T>`
specialisation. `RoutineTable.AFrameReachesOnlyTheRoutinesOfItsTag`,
`RoutineTable.TwoTypesWithOneTagAreRefused` and
`RoutineTable.AClaimedTagCollidesLikeARegisteredOne` pin these.

!!! danger "Conditions must be designed carefully"
    Every matching routine of a type runs, so two `receive`s on one type with
    overlapping conditions will both update the same payload. Treat conditions
    as value disambiguators (the type is already the tag's), and either keep
    updates idempotent or make their conditions disjoint. Two payload types of
    one size do not cross-match, because a routine never sees another type's
    frames.

!!! note "Routine chains are synchronous"
    The loop runs the whole chain for one frame inside `Backend::poll`, on the
    loop thread, before the next frame is taken. A timer body and a posted
    task run on the same thread between frames. The only writers against your
    state outside that thread are the kernel-side routines, in the kernel. The
    frame borrows the memory of the backend (an AF_XDP UMEM frame, an arena
    slot) and is valid until the sink returns. A chain dispatched on another
    thread would read a slot the backend has reused. A routine that
    needs the bytes later takes the frame or copies the payload.

## When to pick user space over the kernel side

| Pick user-space when…                                | Pick kernel-side when…                                  |
|------------------------------------------------------|--------------------------------------------------------|
| Update logic needs allocations, libc, or syscalls.   | Condition + update are simple field comparisons.       |
| You need access to user-space objects (loggers, app state beyond `State`). | The packet must not cross the syscall boundary at all. |
| The active backend has no offload (`Backend::offload()` null: RDMA, the io_uring example). | Latency is critical and the backend is UDP / AF_XDP.   |
| You're prototyping.                                  | The condition + updates fit the [DSL](dsl.md) cleanly.  |

The two registrations have the same parts: the payload type, a condition and
the updates. The kernel-side form takes them as DSL objects (`meta::Condition`,
`meta::Updates`) with a verdict, so switching from `receive` to
`receive_kernel` is mostly mechanical once the DSL is set up.
