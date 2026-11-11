# Registers

!!! info "Source of truth"
    - [`include/runtime/registers/`](https://github.com/swystems/commpass/tree/main/include/runtime/registers):
      `tag.h`, `message.h`, `core.h`, `deadline.h`, `engine.h`, `register.h`.
    - [`src/runtime/registers/`](https://github.com/swystems/commpass/tree/main/src/runtime/registers):
      `core.cpp`, `engine.cpp`.
    - [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h):
      `Commpass::create_register` and the capability predicates.
    - [`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h):
      the reference algorithm built on top. Example code, not library code;
      `abd_message_core.h` and `abd_onesided_core.h` are its single-plane renditions.
      The three share the word's packing, the two rules of the algorithm and the helpers over a set of ranks
      through `abd_shared.h`.
    - [`tests/unit/runtime/register_*_test.cpp`](https://github.com/swystems/commpass/tree/main/tests/unit/runtime):
      the primitive layer, the planes, the batches, the roles, the deadline.
    - [`examples/protocols/tests/register_create_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/register_create_test.cpp):
      creation and the handle.
    - [`examples/protocols/tests/abd_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/abd_test.cpp)
      and [`examples/protocols/tests/abd_split_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/abd_split_test.cpp):
      the algorithm.

    The engine's mechanics, function by function, are
    [The engine, step by step](../internals/engine-walkthrough.md).

## What the library gives you

An **unsafe replicated register**: one independent raw slot per replica, plus
three primitives that each act on exactly *one* of those slots.

```cpp
auto instance = Commpass::init(iface, peers, options);
registers::Register<std::uint64_t> reg = instance.create_register<std::uint64_t>("epoch");

const std::size_t   n   = reg.replicas();  // the MEMBER-role nodes (all of them, by default)
const std::size_t   me  = reg.self();      // this node's replica rank; throws LogicError (register-use) on a CLIENT
const std::uint16_t wid = reg.wid();       // this node's writer id; defined on every node

reg.write(me, 42);                          // overwrite ONE replica's bytes
std::uint64_t v    = reg.read(0);           // read ONE replica's bytes
std::uint64_t seen = reg.cas(1, 42, 43);    // swap ONE replica's bytes iff it holds 42
```

!!! danger "This is a building block, not a shared variable"
    `registers::Register<T>` makes **no consistency promise whatsoever**. Every
    operation names the replica it acts on. The replicas can and will
    disagree; nothing is ordered across replicas, and nothing is written back.
    Turning these primitives into a linearizable register is the *caller's*
    job: see [Building algorithms on top](#building-algorithms-on-top).

What the engine does promise is exactly two things:

- **Exactly-once at the replica the operation names.** A retransmission is
  answered from that replica's reply cache and never re-executed. That is what
  makes a `cas` (not idempotent) and a `write` (able to resurrect an
  overwritten value) safe to resend. See [Exactly-once](#exactly-once).
- **A rank names the same node everywhere**. The member rank *is* the
  node's [position](../internals/cluster.md#positions-the-one-per-remote-key):
  its index in the peer list sorted by **(default IP, UDP port)**, self
  included, which every node computes from the same list. The replica space is
  that order filtered to the `system::Role::MEMBER` nodes, since only those
  host slots (see [Membership roles](#membership-roles)). The port is part of
  the key because it is what tells two commpass processes on one host apart.
  Co-hosted processes get distinct, **adjacent** ranks in port order. An
  IP-only key would leave them on one key, and an unstable sort could then
  order them differently on every node. A register is paired across nodes by
  the hash of its name, so the message plane needs no creation order. The word
  index of the one-sided plane still follows the creation order of the
  one-sided registers: the creation contract below.

The three primitives, on any one rank:

| Primitive | Effect on that replica's slot | Result |
|-----------|-------------------------------|--------|
| `read(rank)` | none | the slot bytes |
| `write(rank, v)` | overwritten with `v`, unconditionally | none |
| `cas(rank, expected, desired)` | `desired` installed **iff** the slot holds `expected` (a full byte compare) | the bytes observed **before** any swap: equal to `expected` iff the swap happened |

A `cas` whose compare *failed* still **succeeded** as an operation: it reports
what was there instead. Failure means "no answer", never "rejected".

### Creation

`create_register<T>` is called between [`init`](../api.md#init) and
[`run`](../api.md#run), like every other registrar on `Commpass`, and every
node creates the same registers. `T` must be trivially copyable,
default-constructible, at most `registers::MAX_VALUE_SIZE` (**1024**) bytes,
and have **unique object representations**
(`std::has_unique_object_representations_v<T>`: no padding bits). All four
are `static_assert`s on `registers::Register<T>`. The last one is the `cas`
contract: the compare is **representation equality**. The replica compares
all `sizeof(T)` bytes of `expected` against the slot, the NIC the whole word.
A padded `T` would therefore make two equal values compare unequal on
whatever the padding happened to hold. Pack it, or reorder the members. The positive case
over every value type in the tree is
`RegisterCreate.ValueTypesHaveUniqueObjectRepresentations`; a padded `T` is a
compile error by design.

!!! warning "A register is its name; the one-sided registers also need one creation order"
    The register id on the wire is the 16-bit hash of the name
    (`registers::register_id`). Two nodes that created their registers in
    different orders pair the same register. Two names whose hashes collide
    are refused at `create_register` (`ConfigError`,
    `register-tag-collision`; rename one). Every request also carries the
    plane (the header's `plane`) and, for a write or a compare-and-swap, the
    value size. A replica holding a register of another size or plane under
    that id answers `ERROR` with its own size and plane. A reply of another
    size is caught on the client. The client's batch then fails with
    `ConfigError` (`register-mismatch`) at its first round instead of pairing
    two different registers silently. What creation order still fixes is the
    one-sided **word index**, consumed in creation order. That is what makes
    one node's word `w` the same one-sided register as its peers' word `w`
    without an agreement round. The one-sided registers must therefore be
    created in the same order on every node.

`registers::Register<T>` is a small copyable handle: an engine pointer and an
id. Its constructor checks the register's size and existence (`LogicError`,
`register-use`, for a mis-sized `T` or an id no register has). `Commpass` owns
the engine, created lazily by the first `create_register`; it is declared
after the backend and the loop, so it is destroyed before both. A single-node
instance (`init` without peers, hence no backend) is one replica: every
operation is a self operation, executed in-process without a packet. A single
node that joined as a *client* (see the next section) has an **empty**
replica set, and the first `create_register` throws.

### Membership roles {#membership-roles}

A node joins the cluster in one of two roles, chosen at init
(`Commpass::Options::role`, a `system::Role`) and carried by the discovery
record. Every node therefore derives the same replica set with no agreement
round:

- **`Role::MEMBER`** (the default) is a full member: it hosts one slot per
  register, serves requests, is counted in quorums, and may issue operations.
- **`Role::CLIENT`** issues operations but hosts nothing. It never serves:
  `answered_without_executing` drops every incoming request, while the
  internal receive routine is still registered because the client needs the
  reply intake. It is never a batch target, and it advertises **0** one-sided
  atomic words so no peer posts to it.

A *server-only* node is not a third role: it is a MEMBER that never issues
operations. That is a behaviour of the application, not a property the
library needs to know about.

The one (IP, port) sort defines **two identity spaces**:

| Space | Who is in it | What it keys |
|---|---|---|
| **member rank** (`wid()`) | every node, any role | this node's writer id for tags. The replica-side reply-cache entries, one per (client, register). Sender resolution: any member, a CLIENT included, may be a client of ours |
| **replica rank** (`self()`, batch `rank` arguments) | the MEMBER-role nodes, in the same order | `replicas()`, quorums, vote and dead-rank bitmasks, one-sided word gates and batch fan-out targets |

On an all-MEMBER cluster the two coincide. On a mixed one they do not, and
the split has a sharp API consequence. `Register<T>::self()` is this node's
**replica** rank and **throws** `LogicError` (`register-use`, "this node is
not a replica") on a client. `Register<T>::wid()`, the member rank, is
defined on every node and is what an algorithm should mint tags from; the ABD
cores do exactly that. A cluster whose every node is a CLIENT has nobody to
host a slot: `create_register` throws `ConfigError` (`register-config`, "a register
needs at least one replica in the cluster"). Pinned by
`RegisterRole.MixedClusterSplitsRankSpaces`, `RegisterRole.LocalClientSelfThrowsWidWorks`
and `RegisterRole.EmptyReplicaSetThrowsAtCreate` in
`tests/unit/runtime/register_role_test.cpp`.

### The two planes

A register's plane is resolved at creation and never changes. The default,
**`Plane::AUTO`**, takes the one-sided plane when every one of its gates below
holds, and the message plane otherwise. The choice is logged once at INFO with
the gate that decided it
(`register epoch: the message plane (the backend has no one-sided plane)`) and
read back through `Register<T>::plane()`, which returns `MESSAGE` or
`ONE_SIDED`, never `AUTO`. The two planes have the same semantics (the
exactly-once guarantee, the batch, the deadline); what differs is the path.
An explicit plane is honoured: `MESSAGE` never takes the word, `ONE_SIDED`
throws the first gate it fails rather than degrading.

```cpp
enum class registers::Plane : std::uint8_t { AUTO, MESSAGE, ONE_SIDED };

struct registers::RegisterOptions {
  registers::Plane plane = registers::Plane::AUTO;
  std::chrono::microseconds retransmit_floor{DEFAULT_RETRANSMIT_FLOOR};  // message plane: the resend interval's floor (200 us)
  std::chrono::milliseconds retransmit{DEFAULT_RETRANSMIT};              // message plane: the interval's ceiling and the first interval (5 ms)
  std::size_t give_up_after{DEFAULT_GIVE_UP_AFTER};                      // message plane: ceilings of a replica's silence before it is given up (200: 1 s)
};
```

The message plane retransmits an unanswered request at an interval it
**measures**. Per replica it keeps the smoothed round trip and its variance
(Jacobson's estimator), fed by the replies to requests that were *not*
retransmitted. That is Karn's rule: a late answer to a first transmission
never halves the estimate. A batch's interval is the slowest live replica's
`srtt + 4·rttvar`, clamped between `retransmit_floor` and `retransmit`;
before the first sample it is `retransmit`. Every retransmission of a batch
**doubles** its next interval up to `retransmit` (Karn's backoff): an
unanswered request costs a slow replica a few duplicates, not a storm. A flat
interval at the floor would fill a slow serving node's receive queue with
copies of one request and make it look silent. `Engine::round_trip(rank)` and
`retransmit_interval(reg_id)` read them.

`create_register` checks the three fields whatever the plane the register
takes, and throws `ConfigError` (`register-config`) on a value out of its
range. `retransmit_floor` and `retransmit` are positive: the interval is the
period of one of the loop's crons, and the loop cannot run a cron of period
zero. The floor is at most the ceiling, since the interval is clamped between
the two. And
`give_up_after × retransmit` fits in nanoseconds, the unit the give-up bound is
counted in; a `give_up_after` of zero is accepted and leaves no bound on the
silence.

A replica **silent** for `give_up_after` ceilings (`give_up_after × retransmit`,
1 s by default) is **given up**. It is marked unreachable with the engine's
own mark (the cluster's flag; see [Failure semantics](#failure-semantics)),
said once at WARNING, and counted in `Engine::give_ups`. The batch whose event found the
silence is re-evaluated at once; every other batch at its next retransmission
tick. The silence is the *register's view of the rank*, across batches. The
register's clock for a rank starts at the first request it sends the rank
after the rank's last frame, a first send or a retransmission alike. Any register
frame from the rank (a reply, a request of its own, a probe's answer) ends it.
So a dead minority replica is given up within the bound although every batch
completed on the others. A replica that keeps talking is never given up,
however slow one reply is. A register with a tight bound gives up only the
replicas *it* asked. A hasty detector register beside a patient data register
does not give up the slow replica of the data register. The bound is in time,
whatever the measured interval retransmitted in between. A count of
retransmissions would depend on that interval: at the floor, the first few of
a batch are sent within a millisecond. It is read at the engine's events, a
batch's issue and a retransmission tick, at two events at least a ceiling apart
before the mark. The first event after a stall of this node's own loop runs
before the poll that delivers the frames waiting in its socket. Two events
without a poll between them (two batches issued back to back) are one strike.
The default is a second's worth. A shorter bound is the order of a
scheduler's stall on a shared host, and a false give-up with no slack in the
quorum ends the protocol.

- **`Plane::MESSAGE`** serves every primitive from the replica's loop, over
  `Backend::send` / `poll`. It works on **every** backend, and on no backend
  at all (a single node).
- **`Plane::ONE_SIDED`** serves one naturally aligned 8-byte word out of each
  node's [atomic word plane](../internals/backends.md#atomic-word-plane),
  straight from the replica's NIC. `read` is a one-sided READ, `cas` a
  one-sided CAS, `write` a posted one-sided WRITE. The replica's CPU is never
  involved; a one-sided register is **not** served by the message path at all
  (`answered_without_executing` returns true for one, since its state *is*
  the word). It is available on RDMA only. `Engine::create` **throws**
  `ConfigError` rather than degrading silently, naming the first requirement
  that failed: `plane-unsupported` when this instance has no plane,
  `register-config` when the register breaks a rule. The gates, in order:

    1. `value_size == 8`. The shape gate runs first on purpose: it is the
       useful answer on a laptop with no RDMA at all.
    2. The backend has a one-sided plane (`Backend::one_sided()` is not null:
       RDMA in the tree).
    3. The plane serves atomics (`OneSided::supported()`) *and* the interface
       reports `is_rdma_atomic_supported()`.
    4. This register's word index is inside the **local** atomic plane.
    5. This register's word index is inside **every replica peer's
       advertised** word count. What a peer advertised, never its capability
       flag: the advertised count is what every post is bounded against, and
       a gate on the flag could let two nodes resolve differently. Only
       **replica** peers are consulted. A CLIENT-role peer hosts no words,
       advertises 0 by role, and must not veto a plane it takes no part in
       serving.

Ask before you create, from `Commpass` (what `AUTO` asks for you). The ABD
example's `with_auto` asks the same predicates, because its two planes carry
different value types and must know the plane before the register's type:

```cpp
std::size_t n     = instance.cluster_size();           // members, self included, whatever their Role
bool        avail = instance.one_sided_supported();    // gates 2-3, and every replica peer advertising a non-empty plane
std::size_t left  = instance.one_sided_words_left();   // gates 4-5, as a count
```

The engine's `one_sided_gate(value_size)` is the five gates in order as one
function. It returns the first failure's reason and whether the plane is
missing (`plane-unsupported`) or the register breaks a rule
(`register-config`), or nothing when every gate holds. That is what `create`
resolves `AUTO` by and what an explicit `ONE_SIDED` throws. Pinned by
`RegisterPlane.TheGateNamesTheFirstFailure`,
`RegisterPlane.AnExplicitOneSidedPlaneStillThrowsItsGate` and
`RegisterPlane.AutoTakesTheMessagePlaneWithoutRdma` in
`tests/unit/runtime/register_plane_test.cpp`, and on a device by
`RegisterPlane.AutoTakesTheOneSidedPlaneWhenEveryGateHolds` in
`tests/privileged/runtime/register_auto_test.cpp`.

### Limits

| Limit | Value | Enforced by |
|-------|-------|-------------|
| Register value | at most **1024** B (`MAX_VALUE_SIZE`), non-zero | `Register<T>` `static_assert` and `Engine::create` |
| Value of a register you `cas` on the message plane | at most **512** B: the body is `expected‖desired` in one packet | `Batch<T>::cas` `static_assert` and `Engine::batch_cas` (`payload-too-large`) |
| One-sided register value | exactly **8** B | `Engine::create` |
| Members | at most **64** (`MAX_REPLICAS`). The cap is on every node, any role: wids are member ranks, and the replica-spaced vote masks (one `std::uint64_t` each) fit beneath it | the `Engine` constructor throws `ConfigError` (`register-config`, "the registers support at most 64 members") above it |
| One-sided registers per cluster | the smallest **replica**-advertised atomic plane, one word each. Locally **127** words: the plane's 128 less the probe's. A CLIENT advertises 0 and is not counted | `Engine::create`, gates 4 and 5; `one_sided_words_left()` reports the remainder |

## The batch

One `batch()` is **one fan-out over one register**: at most one operation per
rank, then exactly one await, blocking (`await`) or asynchronous
(`await_async`). That is the shape a quorum round wants, and the only way to
get pipelining. The operations are *queued*, not issued; nothing reaches the
wire, and no RDMA post is made, before the await.

```cpp
auto b = reg.batch();
for (std::size_t r = 0; r < reg.replicas(); ++r) {
  b.read(r);                       // one op per rank, queued
}
if (b.await(reg.replicas() / 2 + 1, 50ms)) {   // wait for a majority, bounded
  for (std::size_t r = 0; r < reg.replicas(); ++r) {
    if (b.ok(r)) { use(b.value(r)); }    // results stay readable
  }
}
```

A batch is a **state machine of the instance's loop**: the await issues it,
and the loop completes it. The replies arrive as frames through the engine's
routine, the one-sided completions through the plane's completion handler;
the retransmission and the deadline are timers of the loop. Nothing in the
engine blocks on its own.

- **Several batches in flight.** Up to `Engine::MAX_BATCHES_IN_FLIGHT` (64)
  batches may be open at once on an instance. Each is keyed by its own op id
  (the message plane) and its own landing slots (the one-sided plane). A
  reply therefore counts for the batch it answers and no other. The op id
  carries the batch's index in its low six bits, so a reply finds its
  batch with one read of the table. The ids still increase per sender, which the reply
  cache relies on. Pinned by `RegisterBatch.TwoBatchesInFlightCompleteIndependently`. They are
  on **different registers**: a second `batch()` on a register with an
  open one throws `LogicError` (`register-use`) before any send, the open
  batch untouched. The message: "one batch in flight per register; a second
  register pipelines". The register takes its next batch once that one
  completed, expired, failed or was destroyed. Two open batches on one
  register from one client would not be covered by
  [exactly-once](#exactly-once). Pinned by
  `RegisterBatch.ASecondBatchOnOneRegisterIsRefusedByCode`. The 65th `begin_batch`
  throws `LogicError` (`batch-state`, "register batches: 64 already in flight").
- **One operation per rank**, enforced ("register batch already has an operation
  for this rank"), as is the rank range ("register batch rank out of range").
  Pinned by `RegisterBatch.OneOpPerRankEnforced` and `RegisterBatch.RankOutOfRangeThrows`.
- `await(k)` returns `true` once `k` operations have succeeded, and the batch
  is **closed** when it returns: a later reply to it is a stale one, dropped
  and counted. `await_async(k, on_complete)` returns at once and runs
  `on_complete(true)` on the loop thread at the `k`-th success. It runs
  `on_complete(false)` at the deadline, on a replica's refusal of the
  register, or (one-sided) when every post resolved short of `k`. Pinned by
  `RegisterBatch.OnCompleteRunsOnTheLoopThreadAtTheKthSuccess`.
- `ok(rank)` and `value(rank)` stay readable **as long as the handle lives**:
  the results are the batch's, and the handle's destructor is what ends the
  batch (`Engine::end_batch`).
- A batch whose handle dies **before** its await is abandoned; one whose
  handle dies **while it waits** stops waiting (its timers stop, its callback
  never runs). On either plane the engine simply stops caring about the
  answers. A late reply is counted stale. A one-sided post still in flight is
  left in flight, freed by the backend's drain when its completion lands. Pinned by `RegisterBatch.AnAbandonedBatchStopsItsTimersAndDropsItsLateReply`.
- The await **issues every queued operation before anything can complete**,
  even when `k` is already met. Self operations on the message plane execute
  at queue time (see below), so `write(self); write(peer); await(1)` reaches
  the await with the count already satisfied. Completing there without
  issuing would silently drop the peer's write, which is precisely what a
  quorum write to `n` replicas needs delivered. Pinned by
  `RegisterBatch.AwaitIssuesEveryQueuedRemoteOp` in
  [`tests/unit/runtime/register_batch_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/unit/runtime/register_batch_test.cpp).

### A stale handle cannot reach another batch

A `Batch<T>` handle is stamped with the **generation** the engine issued at
`batch()`, and every call presents that generation back. The engine resolves
it to that batch's state and to nothing else. A handle that names no batch,
moved from or outliving its batch, therefore *fails* instead of operating on
another one. That matters beyond tidiness: another batch may belong to a
register of a different `value_size`, and the engine copies `value_size`
bytes in and out of the caller's argument. A `Batch<std::uint8_t>` reaching
the batch of a `std::uint64_t` register would read past the argument it was
given.

| Call | Requires |
|---|---|
| `read` / `write` / `cas` / `await` / `await_async` | the handle's own batch, still **open** (not yet awaited or completed). Otherwise "register batch handle is stale" (a moved-from handle's) or, for its own batch, "register batch is issued" (awaited, still in flight) or "register batch is closed" (completed or abandoned). A second await is "register batch already awaited" |
| `ok` / `value` | the handle's own batch, **open or completed**: the results live as long as the handle |
| the destructor | ends the handle's own batch and no other; a moved-from handle ends nothing |

A moved-from handle carries generation `0`, which the engine never issues, so
everything on it throws `LogicError` (`batch-state`). Pinned by
`RegisterBatch.StaleBatchHandleThrows` and `RegisterBatch.MovedFromBatchHandleIsInert`.

### What `await` means on each plane

Both planes wait the same way. The blocking `await` is the loop's `step()`
for as long as the batch has not completed. Every frame goes through the
**full routine chain**: this node keeps serving as a replica and keeps
serving the application's routines. Every timer runs. The batch completes
from the reply intake, the completion handler or its deadline timer. The two
differ in how they issue and retry:

| | Message plane | One-sided plane |
|---|---|---|
| Issue | one packet per remote operation. **Self operations execute in-process at queue time**, with no packet | one post per operation, self included (over the loopback queue pair). Ranks dead on this plane are skipped |
| Completion | a reply frame, matched to its batch by op id and register, to its rank by the sender | a completion the backend's one send-queue drain hands to the plane's handler, matched to its batch by landing slot |
| Retry | a cron of the loop resends every unanswered request at the measured interval, doubled per retransmission up to the ceiling. The interval: the slowest replica's `srtt + 4·rttvar`, clamped between `retransmit_floor` and the `retransmit` ceiling, the ceiling before a sample. A replica silent for `give_up_after` ceilings is given up | never reposts |
| Completes | at the **k-th success** | at the **k-th success** |
| No deadline | completes with `true`, or fails once a replica the batch cannot do without is given up or marked unreachable: `await` throws `EnvironmentError` (`peer-unreachable`), `await_async` gets `false` | completes with `true`, or **fails** if every posted operation completed and fewer than `k` succeeded: `await` throws `EnvironmentError` (`peer-unreachable`), `await_async` gets `false` |

An `await(k)` with `k` greater than the number of operations the batch queued
is unsatisfiable by construction. Both planes throw it back immediately
(`LogicError`, `batch-state`) rather than waiting to the deadline and
reporting what looks like a slow peer. The message: "register batch cannot reach k
successes: only m operations queued". The batch is closed by the refusal.
Pinned by
`RegisterBatch.AwaitBeyondQueuedOpsThrows`.

!!! note "A one-sided batch stops at the k-th success, like the message plane"
    Each post returns the
    [landing slot](../internals/backends.md#landing-rings) its operation owns,
    and the batch records them; a completion belongs to this batch iff its
    slot is one of those. What is left in flight when the k-th success lands
    simply **stays** in flight. The backend's ring identifies a completion by
    its slot *and* the generation of that slot. The drain that eventually
    dequeues a straggler therefore recognises an operation nobody owns and
    frees it, instead of reading it as the result of the next batch. There is
    no drain, no tail, and no phase paced by the slowest live replica.

    A **dead** replica still costs one round. Its completion comes back with
    an error once the queue pair's retries are spent. The backend then marks
    the peer unreachable (the cluster's flag, one source of truth for both
    planes), and no batch posts to it again. Failures are crash-stop here.

    A rank whose landing ring is momentarily full (four operations towards it
    abandoned and still unreaped: a wedged device) is **skipped for that
    batch** and logged. It is not dead, and its ring frees itself as those
    completions arrive.

A posted one-sided **WRITE** harvests no value: its landing word holds the
value this node *staged*, since the source of a one-sided write must itself
sit in a registered region. Reading it back would report our own operand as
the replica's state. The completion reports its *kind*, which is how the
engine knows not to harvest it; `ok(rank)` is the whole result of a write.

## Exactly-once

The message plane's replica side is one internal raw receive routine,
registered on the first `create_register` when a backend exists. It sits
under the [tag](../internals/net.md#frame-header) of `RegisterHeader`: the routine
table hands it the engine's frames only. That tag is pinned, `REGISTER_FRAME_TAG`
(0x0058), where a payload's tag is otherwise the hash of its type's name. Its
condition size-gates the frame: a short packet must never be sliced as a header.

Every register message is a 24-byte `RegisterHeader` followed by `value_bytes` body bytes:

```text
version reserved type plane | reg_id | value_bytes | op_id | detail
   1       1       1    1   |   2    |      2      |   8   |   8     = 24 bytes
```

`value_bytes` is checked against the kind before anything else happens, and
the kinds do not all carry one register value. `READ`, `WRITE_ACK`, `ERROR`,
`PROBE` and `PROBE_ACK` carry **nothing**; `READ_REPLY`, `WRITE` and
`CAS_REPLY` carry **one** value. A `CAS` body is **two**, `expected‖desired`,
which is where the 512-byte cap on a CAS-able value comes from. `detail` is
the per-kind auxiliary word: the swapped flag of a `CAS_REPLY`, the register
size of an `ERROR`, 0 elsewhere. A `PROBE` names no register (`reg_id` and
`op_id` 0): the engine answers it with `PROBE_ACK` before the register
lookup, on every node that has the routine. The layout and the kinds are
pinned by `RegisterMessage.HeaderLayoutIsPinned` and `RegisterMessage.KindsArePinned`
in `tests/unit/runtime/register_message_test.cpp`.

Each replica keeps one `ReplyCache` **per (client, register)**, created when
the pair's first `WRITE` or `CAS` is served. It holds the last op id it served
for that client on that register, that reply's kind, `detail` and value
bytes. It holds under one condition, which the engine enforces: **a client
has at most one operation in flight per register**. A second `batch()` on a
register with an open one throws `LogicError` (`register-use`). A batch is one fan-out
over one register, and the op ids of a client come from the engine's one
counter. With one open batch per register they are therefore monotone on that
register, and only the newest can still be waited on. One entry per pair then
suffices, and a replay is a retransmission of the same op on the same
register. Two batches open on one register from one client would break it.
The entry would hold the newer op id. A lost reply to the older would be
`DROP`ped as a stale duplicate when retransmitted, and the older batch would
wait to its deadline. That is why the engine refuses the second; a second
register pipelines. A CLIENT-role node, which never serves, holds none; a
one-sided register, never served by the message plane, adds none.
`ReplyCache::check(op_id, reg_id)` decides:

| `(op_id, reg_id)` against the cached entry | Verdict | What the replica does |
|---|---|---|
| `op_id` greater | `EXECUTE` | run it, cache the reply (write or cas), then send **from the cache** |
| `op_id` equal **and** `reg_id` equal | `REPLAY` | resend the cached reply; **never** re-execute |
| `op_id` equal, `reg_id` different | `EXECUTE` | cannot happen with one entry per (client, register): the entry's register always matches. The check keeps the register as a guard |
| `op_id` smaller, or 0 | `DROP` | a stale duplicate of an op the client already finished on this register |

An operation on register A that arrives after its client moved on to register
B with a higher op id is judged against A's entry alone. It executes, or
replays, as A's own history says.

**Reads bypass the cache.** A `READ` is served from the slot and never
stored. A read is idempotent, and a re-executed read returns a fresher, still
legal snapshot. Caching it would copy the whole slot into the entry on the
hottest path. It would also retire the client's previous cas or write reply,
the one a late retransmission may still ask for. The ordering rule survives
without it. After a read (op *n+1*, not stored) the entry still holds op
*n*. A retransmitted op *n* equals the cached one and replays; a retransmitted
read *n+1* is above it and simply re-executes. A later cas or write (op
*n+2*) claims the entry, after which op *n* is a stale duplicate everywhere.

The order is **execute, cache, reply**, and the reply is built from the cache
so the two can never disagree. A send that throws leaves the cache primed for
the client's retransmission. Pinned in
[`tests/unit/runtime/register_primitive_test.cpp`](https://github.com/swystems/commpass/blob/main/tests/unit/runtime/register_primitive_test.cpp)
by `RegisterPrimitive.ExecutesAndCachesBeforeReplying`, the two hazard tests
(`RetransmittedCasReplaysWithoutReexecuting`,
`RetransmittedWriteCannotResurrectOverwrittenValue`), the per-pair entries
(`OneDedupEntryPerClientAndRegister`, `SameOpIdOnAnotherRegisterIsItsOwnOp`,
`ReplyCacheHasOneEntryPerClientAndRegister` through the
`Engine::reply_cache_entries()` test accessor) and `ReadsBypassTheReplyCache`.
The verdict rules alone are `ReplyCache.*` in
`tests/unit/runtime/register_core_test.cpp`.

The client side matches too. The cache is keyed on `(op_id, reg_id)` and
carries no request kind, so the replica cannot say *which* request a reply
answers. The client checks the reply's kind against the kind it posted for
that rank, or a `CAS_REPLY` could satisfy a posted `READ`
(`RegisterBatch.StaleReplyIsIgnored`).

!!! warning "The monotone rule assumes a trusted cluster"
    The rule is monotone, so a corrupt-but-well-formed request carrying a
    huge `op_id` permanently pins that (client, register) entry above every
    id the client will actually use. The replica then `DROP`s all of that
    client's later operations on that register: the plane has no
    authentication and no way to tell the forgery from the client. The same
    shape applies to a client process that restarted with its op-id counter
    back at 1 (nothing here is persisted). That is moot in practice only
    because the replica set is fixed at discovery and there is no rejoin.
    Both are the ordinary trusted-datacentre-fabric assumption this library
    makes everywhere.

## Failure semantics

A deadline means **expired**. An exception means **a fault**. The two are
never conflated:

- `read(rank, timeout)` returns `std::nullopt`, `write(rank, v, timeout)`
  returns `false`, `Batch::await(k, timeout)` returns `false` **iff the
  deadline expired before the k-th success**. Never "rejected", never "the
  compare failed": a failed compare returns the bytes that were there
  instead. Pinned by `RegisterDeadline.AServedWriteAndReadCompleteWithinTheBound`
  and `RegisterDeadline.ASilentReplicaTimesOutWithinTheBound` in
  `tests/unit/runtime/register_deadline_test.cpp`.
- On the **message plane** a *silent* replica is retransmitted to at the
  measured interval and **given up** after `give_up_after` ceilings of
  silence. Silence is no frame of any kind from it, across batches. The engine marks it
  unreachable with its own mark, and the batches are re-evaluated. One fails
  with `EnvironmentError` (`peer-unreachable`) when it cannot do without the
  replica (below); it completes on the
  others when it can. A deadline shorter than the bound still expires first
  and returns `false`. While the engine's mark stands the replica is
  **probed** every `DEFAULT_RETRANSMIT`: a `PROBE` it answers with
  `PROBE_ACK`, no register touched. Its first frame of any kind takes it back:
  the flag true again, said at INFO, a probe's answer counted in
  `Engine::probes_answered`. Later batches include it. The engine clears only
  its own marks: a mark a backend's completion or the application made is
  neither probed nor cleared by it. Pinned by
  `RegisterBatch.AReplicaThatNeverAnswersIsGivenUpAfterTheBound`,
  `RegisterBatch.AGivenUpReplicaReturnsOnAProbe`,
  `RegisterBatch.AFrameFromAGivenUpReplicaTakesItBack`,
  `RegisterBatch.AMarkTheApplicationMadeIsNotProbed` and
  `RegisterDeadline.AKilledReplicaFailsABatchThatNeedsItOnTheMessagePlane`.
- **A replica marked unreachable** is not waited for. The flag is
  `cluster().remote(p).reachable()`, set false by the first RDMA completion
  that names the peer dead, or by the application (a failure detector's
  hook). A batch that cannot reach its quorum without it fails **at once, on
  both planes**. `await` throws `EnvironmentError` (`peer-unreachable`, "register
  batch needs replica R at position P, which is unreachable"); `await_async`
  gets `false`. Nothing is sent or posted to the dead replica, at issue and
  at every retransmission. A batch the quorum can spare it from simply skips
  it: a quorum write to three replicas with one dead still succeeds on the
  other two. On UDP and AF_XDP nothing but the engine's give-up or the
  application marks a peer; on RDMA a failed send completion marks it as
  well. The flag is one, cluster-wide, and the
  engine remembers which marks are its own: `Engine::marked_by_engine(rank)`.
  Pinned by `RegisterBatch.AnUnreachableReplicaFailsTheBatchAtIssue` and
  `RegisterBatch.AGivenUpRankIsSparedWhenTheQuorumCanDoWithoutIt`.
- On the **one-sided plane** a rank whose completion failed is **retired**
  for the run. The retirement is the engine's own per-rank bit, set on the
  first failed completion with a WARNING and never cleared. Every one-sided
  batch reads it beside the flag. A replica a probe takes back over the
  message plane stays retired here. On RDMA the failed completion is the
  backend's mark on the flag as well, which the engine never probes or
  clears. In practice that replica is dead on both planes for the rest of the
  run. The flag is one
  bit, so a replica the application also marked while the engine's mark stood
  is taken back by the engine's return: a known limit. The retirement is a bit
  of its own, so a return on the message plane and a retirement on the
  one-sided plane do not fight over the flag; `Engine::retired(rank)` says.
  `DSM-PEERS unreachable` reports the flag, on every plane. An operation can
  additionally **throw**, and it can throw from a *deadline-bounded* call.
  Once every operation the batch posted has completed, the quorum question is
  settled; a dead peer's completes too, flushed with an error. Fewer than `k`
  successes is then a fault, not a slow round. `await` then raises
  `EnvironmentError` (`peer-unreachable`, "register batch lost its quorum: only N
  of M replicas completed") rather than returning `false`. A dead replica
  cannot be waited out. The failed completion marked it unreachable, so the
  next batch that needs it fails at issue, without a post. Pinned by
  `RegisterBatch.ARetiredRankStaysRetiredOnTheOneSidedPlane`.

!!! note "The deadline bounds the call, on both planes"
    A one-sided `await` returns the instant its quorum is in, and the instant
    its deadline expires; whatever is still in flight is left in flight.
    There is no drain to overrun the deadline with, and no bound beyond it. A
    completion is matched against the record of the batch in use that posted
    its landing slot. An abandoned operation's slot is held by no batch in
    use any more, so a later drain frees it without confusing it for
    anybody's answer. The message plane behaves the same way, and its late
    replies name an op id of a closed batch: stale, dropped and counted
    (`Engine::stale_replies`).

!!! note "Stale completions are harmless, so nothing is poisoned"
    A batch that walks away from an operation (deadline, quorum reached,
    quorum loss, exception, a batch destroyed without an await) leaves it in
    flight deliberately. Whichever call dequeues that completion later
    matches it against the ring, finds an operation nobody owns, frees the
    landing slot and moves on. The backend's one send-queue drain runs from
    `poll` and from the head of a post (once per batch of posts, or when a
    pool runs low). It also runs from a blocking one-sided verb and from
    `RemoteMemory::read`. There is no poisoned state, no drain bound, and no
    guard locking the blocking verbs out.

    The one bounded consequence is a target with all four of its landing
    slots held by abandoned operations, which needs a device that stopped
    completing work. The *next* post **to that target** then throws
    `LogicError` (`landing-ring-exhausted`, "RDMA one-sided landing ring
    exhausted for this target"), and keeps throwing for as long as none of
    them has landed. A batch skips that rank for the round and keeps going;
    every other target, both planes, and the rest of the process are
    unaffected.

## Building algorithms on top

The primitives are deliberately the *whole* library surface. Linearizability,
quorum intersection, tags, write-back: all of it lives **above** the library,
in the algorithm you write.

[`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h)
is the reference: multi-writer **CAS-ABD**, a pure consumer of the public API
(nothing in it could not be written outside this repository), one driver over
either plane. The file reads top to bottom. The two planes come first:
`abd::MessagePlane<T>` and `abd::OneSidedPlane<T>`, each owning its
`registers::Register` and packing a `(seq, wid, value)` triple into its word;
the `RegisterPlane` concept spells the interface. Then the driver as free
functions: `query`, the first-phase survey; `install`, the second-phase CAS
rounds with `harvest`. `read_with` and `write_with` run over them, with
`Survey`, `ReplicaSet` and `Newest` as the named state. Then the handle.
`abd::AtomicRegister<T>` offers a linearizable register:

```cpp
abd::AtomicRegister<std::uint16_t> r(instance, "epoch", abd::Plane::MESSAGE);
r.write(42);                    // blocking, linearizable
std::uint16_t v = r.read();     // blocking, linearizable
auto maybe = r.read(50ms);      // deadline variant
```

Three renditions of the same algorithm ship side by side, and `abd_core.h` is
the **canonical** one. It is the only one both planes are served from, and
the one a protocol fix must land in first.

| File | Plane | Why it exists |
|---|---|---|
| [`abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h) | both, through one plane interface | canonical: one driver, no duplication |
| [`abd_message_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_message_core.h) (`abd_message`) | message only | the plain reading: the wire value *is* `Stamped<T>`, the register *is* `registers::Register<Stamped<T>>`, the driver reads top to bottom with no template indirection |
| [`abd_onesided_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_onesided_core.h) (`abd_onesided`) | one-sided only | the same, concretely over the 8-byte `CasWord` and `registers::Register<std::uint64_t>` |

The two single-plane files are copies, deliberately: a fix must be applied to
all three. `AbdSplitRules.ThreeRenditionsAgree` in
[`examples/protocols/tests/abd_split_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/abd_split_test.cpp)
compares the duplicated decision rules across the three namespaces, so the
copies cannot drift silently. The short ABD program on this API is
`examples/clean/c_abd.h` (`cabd`, both planes behind one driver): a reader's
entry point, outside `ThreeRenditionsAgree`, measured by the matrix cell
`registers, message plane, clean program`.

A fourth file beside them is a *different algorithm*, not a rendition:
[`examples/protocols/abd_classic_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_classic_core.h)
(the `abd_classic` benchmark, pinned by
[`examples/protocols/tests/abd_classic_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/abd_classic_test.cpp))
is **classic** message-passing ABD, with install-if-greater replicas. That
replica rule is an *order*-conditional install (`keep max((tag, value))`),
which the register primitives cannot express from the client side. They offer
only the unconditional `write` and the byte-equality `cas`, and a `cas` loop
that retries while the compare fails *is* CAS-ABD. So the example builds its
own wire protocol on the public routine surface instead. It has its own
24-byte header under its own magic pair (`0xAB 0xD0`; the library's engine is
told apart by its frame tag). It has one receive routine serving both
protocol halves, `Backend::send`, and its own retransmission of a silent
phase. What that buys: the second phase is one round trip whatever the write
contention, since the replica merges locally and there are no CAS retry
rounds. The value budget is
the example's own: up to 1024 bytes even for writes, since nothing ever ships
`expected‖desired` and there is no 512-byte cas cap. What it costs: the API is
event-driven (`read(on_done)` / `write(v, on_done)`, the callback fired from
inside the routine chain, since example code cannot pump the loop from within
it). The example owns its wire format, its retransmission and its exactly-once
story (install-if-greater is idempotent, so no reply cache is needed). It is
not plane-generic: a one-sided NIC serves equality-CAS, not
install-if-greater, so the classic rule exists on the message path alone. Its
replica set is its own too. The handle is constructed with the *names* of
the serving nodes (the runner's first `<servers>` peer-list entries). A
process outside that set issues operations, hosts nothing and drops any QUERY
or PROPAGATE that reaches it. That is the same member/replica split the engine
derives from `system::Role`, drawn here in example code because this protocol
has no engine to derive it from. Ranks (and wids) still span every process;
quorums count servers only. It carries the same per-handle proposal floor as
the CAS-ABD cores (see below), for a sharper reason. A classic replica acks
unconditionally after the install attempt, so an aborted-then-retried write
reusing a seq would certify a mixed-value quorum under one tag.

The rest of this section describes the CAS-ABD algorithm the three renditions
implement.

Every operation is the same two-phase quorum shape:

1. **Query.** One `batch()` reading *every* rank; `await(n/2 + 1)`; harvest
   every answer that arrived and take the maximum tag.
2. **Install** (skipped by a read that can take the [fast path](#the-fast-read)).
   Rounds of `batch()`-ed `cas(rank, seed, target)` over the not-yet-done
   ranks, each round awaiting only the votes the quorum still needs, seeded
   with what the first phase saw. A replica is *done* when its CAS **swapped** or when
   the word it reports already carries a tag at or past the target's. That is
   *success by obsolescence*: it bounds the loop under contention and also
   retires a replica whose earlier reply to us was lost. A replica that lost
   to an **older** tag adopts the observed word as its new seed and is retried.

A caller's timeout bounds the *operation*, not a round of it, so a multi-round
algorithm needs one budget spanning its loop: use
[`registers::Deadline`](../api.md#deadline) rather than hand-rolling one. It
carries the absolute expiry, offers `expired()` to test between rounds, and its
`await(batch, k)` chooses the right `Batch::await` overload. That is the
pitfall it exists for. The overload *without* a duration blocks for as long
as the quorum has not arrived (forever, if it never does). An almost-spent
budget must neither fall back to it nor pass a nonpositive remainder.
`Deadline::remaining()` is floored at 1 ms (`Deadline::MIN_WAIT`), so the last
round still returns promptly with `false` and the loop's own `expired()` check
ends the operation.

A **write** installs the caller's value under a fresh tag, stamped with
the node's `wid`. That is `Register<T>::wid()`, the member rank: defined on
every node, a CLIENT-role writer included, unlike `self()`. The tag's `seq`
is one above *both* the maximum the query found and the last proposal of this
handle (see below). A **read** re-installs the maximum pair it found (the
*write-back*), which is what prevents a new-old inversion. Without it, a
reader using a disjoint majority could return an older value after another
reader returned the newer one.

!!! note "A writer never reuses a proposal sequence number"
    The query's maximum is only a *floor* on the next `seq`; the handle's own
    last proposal is the other (`m_last_seq`). A write that gave up may have
    left `(seq, wid)` at a replica the next query quorum misses. Reusing that
    `seq` for a different value would make one tag name two values. The
    obsolescence exit would then retire the replica still holding the old
    bytes. Two successive reads could return the old value and then the new
    one with no write in between. The floor is per handle and in memory.
    A process restart resets it, exactly like every other piece of state
    here, because the library persists nothing. Pinned by
    `AbdProtocol.AbortedWriteDoesNotReuseItsProposalSeq`.

    Because the floor is per handle, `AtomicRegister<T>` is **move-only** and
    a moved-from handle is **inert**: every operation on it (including
    `plane()` and `fast_reads()`) throws "ABD register handle was moved
    from". Copying, or a defaulted move, would leave the source engaged with
    its own copy of the floor. That would give one `wid` two live handles
    with two floors, which is the tag reuse above; the move marks the source
    hollow. Pinned by `AbdDriver.MovedFromHandleIsInert`.

Two packings behind one interface, because the planes hand out different
shapes (`MessagePlane::make_target` / `value_of` and `OneSidedPlane`'s):

```text
message plane   Stamped<T> = { tag: Tag(seq:48 | wid:16), value: T }   packed, no padding
                (padding would make two equal (tag, value) pairs compare unequal
                 under the byte-comparing primitive CAS -- which Register<T>
                 static_asserts: has_unique_object_representations_v<T>)

one-sided plane CasWord = [ seq:43 | wid:5 | value:16 ]  in the single 8-byte word
                          `------ tag_bits() -----'
```

`CasWord` is **ABD's layout choice** for the raw word the library hands out,
which is why it lives in the example. It is also why the one-sided plane caps
ABD's values at **2 bytes** and its clusters at **32 members**. The 5-bit
`wid` spans every node, CLIENT-role writers included, so the gate is on
`cluster_size()`, not the replica count. That is what lets several commpass
processes per host share a cluster: 3 servers plus 16 client processes are 19
members, not 3. The 43-bit `seq` still budgets about 8.8 × 10¹² proposals
per writer. Another algorithm may pack that word however it likes. The
constructor of `AtomicRegister` rejects both violations, and
`AtomicRegister::with_auto` chooses the plane from `cluster_size()`,
`one_sided_supported()` and `one_sided_words_left()`.

### The fast read

A read stops after the first phase iff a **full quorum** of the answers it collected
reported the *same* maximum tag. That tag is then already durable at a quorum,
so the write-back cannot add anything and the read completes in one round
trip. Reading a register nobody has written is the degenerate case: every
replica unanimously reports the zero word.

`AtomicRegister<T>::fast_reads()` counts how often that happened, per handle,
cumulatively, never reset. The ratio to the reads issued measures how often
the 1-RTT path was actually available. Contention, a concurrent write or a
straggling replica, is what turns a read slow.

Both planes decide over the same shape of evidence. Each stops at the q-th
answer, so a straggler that would have disagreed simply never arrives in time
to be seen. On either plane the test is the same: did the answers I waited
for agree? What still differs is timing, not the rule: the planes have different
latencies, so the *set* of answers that arrives first can differ under
contention. Treat cross-plane ratios as measuring the same property on
different hardware paths.

### Where the guarantees went

Linearizability is a property of the **example**, and it is tested there.
[`examples/protocols/tests/abd_test.cpp`](https://github.com/swystems/commpass/blob/main/examples/protocols/tests/abd_test.cpp)
exercises the word layout and the two decision rules directly, then drives a
step-driven mirror of the driver against five in-memory slots with the
primitive-CAS semantics. Two hand-built schedules first: the write-back that
prevents a new-old inversion, and the `wid` tiebreak under concurrent
writers. Then the aborted-write regression above, and 200 randomized seeds
validated by a register-specific linearizability check over the tags (sound,
not complete). One test at the bottom drives the real `AtomicRegister` over
the real `registers::Register` on a single-node cluster.

The library's own suites pin the primitive layer only:

- the wire layout and kinds (`tests/unit/runtime/register_message_test.cpp`);
- the reply cache (`tests/unit/runtime/register_core_test.cpp`);
- the tag packing (`tests/unit/runtime/register_tag_test.cpp`);
- exactly-once replica service (`tests/unit/runtime/register_primitive_test.cpp`);
- the batch rules and reply gates (`tests/unit/runtime/register_batch_test.cpp`);
- the roles (`tests/unit/runtime/register_role_test.cpp`);
- the id, the mismatch and the deadline (`tests/unit/runtime/register_id_test.cpp`,
  `tests/unit/runtime/register_mismatch_test.cpp`, `tests/unit/runtime/register_deadline_test.cpp`);
- the plane's resolution (`tests/unit/runtime/register_plane_test.cpp`,
  `tests/privileged/runtime/register_auto_test.cpp`);
- creation and handle behaviour (`examples/protocols/tests/register_create_test.cpp`).

!!! note "No register-level read-modify-write, by construction"
    There is no cluster-wide `compare_and_swap` or `fetch_and_add`, and there
    will not be one. An atomic register has consensus number 1, while any
    register-level RMW has consensus number 2 or more. Implementing one over
    asynchronous crash-stop replicas would solve consensus, which FLP rules
    out. `Register<T>::cas` is not a counter-example: it is a *local*
    primitive applied to one replica's bytes, and the quorum loop around it is
    what ABD already needed.

## Threading contract {#threading-contract}

!!! warning "Register operations run on the loop thread; a blocking await is a step"
    Every primitive and every await is issued on the loop thread, the
    instance's one thread. That is the main thread **before**
    `Commpass::run()`, or a program driving the loop with `step()` **instead
    of** `run()`. Inside the loop it is a routine, a timer body or a posted
    task. The blocking
    `await` is a `Loop::step` for as long as the batch has not completed; so
    are the single-rank `read`, `write` and `cas`, which are a batch plus
    `await(1)`. It is therefore refused **inside a callback** of the loop (a
    routine, a `cron` or `timeout` body, a posted task) with `LogicError`
    (`reentrant-step`). There, use `await_async`, whose completion callback
    runs on the loop thread. Pinned by
    `RegisterBatch.AnAwaitInsideARoutineIsRefusedByCode` (from a posted task) and
    `RegisterBatch.AnAwaitInsideADispatchedRoutineIsRefusedByCode` (from a routine
    the loop's poll dispatches).

    Several batches may be in flight at once. A callback that opens its own
    batch and `await_async`es it beside a blocking await of the main program
    is the supported shape. The register plane of `examples/fd.cpp` opens its
    heartbeat write and its pulls from a cron with `await_async`.

While a blocking `await` steps the loop, it dispatches the **full routine
chain** on every frame the backend delivers and runs every due timer. The node
therefore keeps serving as a replica for its peers *and* keeps serving the
application's own routines while it waits, on both planes. The one-sided
completions arrive through the plane's handler, which the backend's one
send-queue drain runs from `poll`. A one-sided batch therefore never pauses
the application's routines for its duration. Those routines may open batches
of their own (`await_async`) but must not block on one.

See [Concurrency model → Register operations](../internals/concurrency.md#register-operations).

## Benchmark {#benchmark}

[`examples/abd.cpp`](https://github.com/swystems/commpass/blob/main/examples/abd.cpp)
is the register benchmark, built on `abd_core.h`: every node is a replica, the
first `<writers>` peers write, the next `<readers>` peers read, the rest only
serve.

```sh
./build/debug/examples/abd <iface> <udp|afxdp|rdma|auto> <auto|message|onesided> \
    <writers> <readers> <ops> name=ip [name=ip ...]

# On a CloudLab cluster, through the harness (the recipe is `just dsm`):
just dsm sm-r320-9 rdma onesided 1 1 2000 true   # backend mode writers readers ops ipoib

# Trailing positionals: results timeout nodes. `nodes` (node_count) is the
# cluster size: the first n inventory hosts become the peer list, and every
# peer is a replica, so it sweeps the quorum (3 -> 2, 9 -> 5). 0 = all hosts.
just dsm sm-r320-9 rdma onesided 1 1 2000 true "" 60 3
```

Each measuring node prints one `DSM-RESULT` line (throughput plus p50, p99
and p999). Its `fast_reads` field is that node's
`AtomicRegister<T>::fast_reads()` at the end of the load. On a reader,
compare it against `ops`; on a writer it stays 0, since a writer issues no
reads. See [Examples](../examples.md) for the full CLI contract.

The measured numbers of the shipped engine are the register cells of the
matrix on each tier. Those are `registers, message plane` (with its
`killed replica` and `clean program` variants), `registers, one-sided plane`
(with its `killed replica`), and the IPoIB variants of both planes.
`just matrix <preset>` runs them and writes the tier's matrix file
([Scenario matrix](https://github.com/swystems/commpass/blob/main/cloudlab/README.md#scenario-matrix)).
The `DSM-RESULT` / `LOAD-RESULT` lines the benchmarks print are
[Record lines](../reference/records.md).

### The primitives alone {#primitive-load}

`abd` measures the *algorithm*: every operation is a quorum fan-out, so its
load is spread over a majority by construction and no single replica is ever
the bottleneck.
[`examples/register_load.cpp`](https://github.com/swystems/commpass/blob/main/examples/register_load.cpp)
is the load benchmark of the primitives *underneath* it. `<clients>`
closed-loop nodes issue `read`, `write` or `cas` at one replica
(`target=one`), at their own slot (`self`) or round-robin (`spread`). Each
has one operation in flight and prints a `LOAD-RESULT` line. Its
`target=one` mode is what finds a single replica's serving capacity, which
the quorum grid cannot.

```sh
./build/debug/examples/register_load <iface> <udp|afxdp|rdma|auto> <message|onesided> \
    <read|write|cas> <one|self|spread> <clients> <ops> name=ip [name=ip ...]

# On a cluster, through the harness (8 clients hammering the highest rank):
just load sm-r320-9 rdma message cas one 8 20000 true
```

`target=one` names rank `replicas() - 1`, the highest (IP, port) tuple, so
the convention is that your pure-server nodes hold the highest IPs;
`ansible/commpass/load.yaml` guarantees it. See
[Examples → `register_load`](../examples.md) for the full CLI contract.

## Non-goals and caveats

- **The engine's frames are its own.** The tag of the frame header names the
  `RegisterHeader` type, so an application payload sharing the instance can never
  reach the engine's routine. Frames shorter than the 24-byte header never
  match.
- **Host byte order on both planes.** The `RegisterHeader`, the value bytes and the
  one-sided word all travel in native byte order; a mixed-endianness cluster
  is not supported. The bootstrap [`OobHeader`](../internals/serialization.md)
  magic is what actually catches such a peer, at discovery time.
- **No dynamic membership.** The replica set is the cluster's MEMBER-role
  nodes as discovered at `init`. Roles are fixed for the process's life, there
  is no reconfiguration, and no rejoin for a rank the one-sided plane retired.
- **Nothing is persisted.** A restarted node's slots are zero-filled and its
  reply caches empty; op-id counters and any algorithm-level sequence numbers
  restart with the process.
- **No pacing, no flow control.** A batch posts or sends every queued
  operation at once; sizing the fan-out is the caller's problem.

## Cross-references

- Exceptions this subsystem raises: [Exception map → the registers' codes](../internals/exceptions.md#code-batch-state).
- The engine, function by function: [The engine, step by step](../internals/engine-walkthrough.md).
- The RDMA machinery underneath: [Backend implementations → Atomic word plane](../internals/backends.md#atomic-word-plane).
- Thread rules in context: [Concurrency model](../internals/concurrency.md#register-operations).
- API signatures: [API Reference → `create_register`](../api.md#create_register).
- The benchmark's CLI: [Examples → `abd`](../examples.md).
- Where ABD sits among the in-tree algorithms (and why `algos/` carries no
  artefact for it): [Reference algorithms](../reference/algorithms.md#shared-memory-registers-abd-cas-abd).
