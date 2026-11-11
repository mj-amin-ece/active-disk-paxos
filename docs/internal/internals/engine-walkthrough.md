# The engine, step by step

!!! info "Source of truth"
    - [`src/runtime/registers/engine.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/registers/engine.cpp)
    - [`include/runtime/registers/engine.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/engine.h)
    - [`include/runtime/registers/register.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/register.h)
    - [`include/runtime/registers/core.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/core.h)
      and [`src/runtime/registers/core.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/registers/core.cpp)
    - [`include/runtime/registers/message.h`](https://github.com/swystems/commpass/blob/main/include/runtime/registers/message.h)
    - [`include/backends/one_sided.h`](https://github.com/swystems/commpass/blob/main/include/backends/one_sided.h):
      the plane the engine posts to.

    Every function named below is one of theirs. When a step moves, this page moves with it.

This page follows one register operation through `registers::Engine`, from
`Register::batch()` to its result. It covers what the engine does on the
client side to issue the operation and complete it, and on the replica side
to serve it. The reference of the register model is
[Registers](../programming-model/registers.md): the planes, the roles,
exactly-once, the failure semantics. The loop whose timers and routines the
engine uses is [The loop, step by step](loop-walkthrough.md). What a post does
inside the RDMA backend is
[The backends, step by step → The one-sided plane](backends-walkthrough.md#the-one-sided-plane-in-one-pass).

## What the engine holds

```text
Engine
├─ the identity spaces (built once, in the constructor)
│    m_member_to_remote    member rank -> RemoteSystem* (null at self): every node, any role
│    m_replica_to_member   replica rank -> member rank: the members of Role::MEMBER, in order
│    m_member_to_replica   member rank -> replica rank, or NO_REPLICA
│    m_local_wid · m_local_replica (empty on a CLIENT) · m_local_role
├─ m_registers       id (the hash of the name) -> RegisterInfo{name, value_size, options, one_sided, word_index,
│                    value_slot, open_batch_generation (of the batch open on the register, 0 when none),
│                    asked_at[rank], struck_at[rank] (the register's silence clock and first strike, per replica rank)}
├─ m_register_index  the registers by id, sorted: find_register bisects it (handle, send_to); m_registers owns the entries
├─ m_last_frame      per replica rank: when its last register frame of any kind arrived (a frame is life)
├─ m_replies         (client, register) -> ReplyCache: the replica's exactly-once entry (empty on a CLIENT)
├─ m_batch_states    the 64 BatchStates, one per batch index, reused: a state's vectors keep their capacity, so a
│                    settled engine allocates nothing per batch; a generation carries its batch index in its low
│                    BATCH_INDEX_BITS (6), a state at generation 0 is free; an op id carries the index the same way,
│                    so the reply intake reads the state at that index and checks the batch there is the op id's; a
│                    one-sided completion (by landing slot) finds its batch with a scan of the states in use
│    m_free_batch_indices       the free batch indices
│    m_deadlines, m_retransmits       one timeout and one cron of the loop per index, created on first use
├─ m_batch_generation · m_next_op_id   the two counters, shifted above BATCH_INDEX_BITS at begin_batch
├─ m_round_trips · m_engine_marks · m_retired · m_probe_timer
│                    per replica rank: the round-trip estimator, the engine's own give-up marks, the one-sided
│                    retirement; the probe cron
├─ the counters      m_give_ups · m_stale_replies · m_unknown_register · m_probes_sent · m_probes_answered
├─ m_one_sided       the backend's plane (backends::OneSided), or null
├─ m_next_word       the next free word of the atomic plane: one per one-sided register, in creation order
└─ m_backend · m_cluster · m_loop · m_actions
                     the backend (null on a single node), the cluster, the loop, the loop's routine table

BatchState   active · generation · reg_id · reg (the register, looked up once per batch) · op_id · one_sided · batch_index
             ops[rank] · operands[rank] · results[rank] · landing_slots[rank] (a post's landing slot, or NO_LANDING_SLOT)
             queued · ok_mask, ok_count · posted, resolved
             first_sent · retransmitted · retransmissions · retransmit_rounds (the message plane's retransmission)
             awaiting · required_successes · done · ok · lost_quorum · unreachable · mismatch · on_complete
```

## Before any operation

**The two identity spaces** (the constructor). The cluster numbers every node,
self included, from the peer list sorted by (IP, port). The member rank is the
[position](cluster.md#positions-the-one-per-remote-key). The replica space is
the positions filtered to `Role::MEMBER`, which host slots, serve and vote. A
cluster of more than `MAX_REPLICAS` (64) members is refused (`register-config`,
"the registers support at most 64 members"). The plane is asked of the backend
(`Backend::one_sided()`). When there is one, the constructor installs the
engine's completion handler on it, and the destructor uninstalls it, because
the backend outlives the engine.

**`create(name, value_size, options)`**, from `Commpass::create_register<T>`.
Its gates, in order, each with the code it throws:

1. No replica in the cluster: `register-config`, "register needs at least
   one replica in the cluster".
2. A size of 0 or above `MAX_VALUE_SIZE`: `register-config`.
3. A retransmission option out of its range, checked whatever the plane:
   `register-config`, the message naming the values. The floor and the
   ceiling are positive, the floor is at most the ceiling, and
   `give_up_after` ceilings fit in nanoseconds.
4. The id, `register_id(name)`, is the 16-bit hash of the name. An id already
   held by this name is `register-config`, "register already exists". An id
   held by another name is `register-tag-collision`. Rename one of them.
5. The one-sided gates, `one_sided_gate(value_size)`, skipped for an explicit
   `MESSAGE`. In order:
    - not exactly 8 bytes: `register-config`;
    - no plane on this backend: `plane-unsupported`;
    - no atomics on the local device: `plane-unsupported`;
    - the local word region exhausted: `register-config`;
    - a replica's advertised plane too small for this register's word:
      `register-config`.

    An explicit `ONE_SIDED` throws the first gate it fails, "register
    one-sided plane unsupported: " and the reason. Under `AUTO` the first failing gate
    selects the message plane, logged at INFO with the reason; every gate
    holding selects the one-sided plane, logged too.

The first register created with a backend installs the engine's routine
(`register_action`). A one-sided register takes the next word index, consumed
in creation order on every node alike. A serving node allocates the register's
slot bytes; a CLIENT allocates none. The register joins `m_register_index` at
its sorted place.

**`register_action`** registers one raw receive on the loop's table under the
tag of `RegisterHeader`, so the table hands the engine its own frames only. Its
condition is the size gate. A frame shorter than the frame header plus the
`RegisterHeader` never reaches `handle`.

## An operation's life

### 1. The batch is opened: `Register::batch()` → `begin_batch`

The handle is a `Register<T>` (`register.h`): the engine's address and the
register's id. Its constructor checks `sizeof(T)` against the register's
`value_size` (`register-use`, "register handle type size mismatch"). An id
no register has is `register-use` too (`register_of`, "register id names
no register"). `batch()` calls `begin_batch(reg_id)`, which checks three
things in order:

- A free batch index. The 65th open batch is refused (`batch-state`, "register
  batches: 64 already in flight").
- The register. An unknown id is `register-use`.
- No batch open on the register (`open_batch_generation`, the generation of the batch
  open on it). A second one is `register-use`, "one batch in flight per
  register; a second register pipelines". The register is freed when that
  batch closes, not when a completed batch's handle ends later.

Then the batch takes its index in the table of batches in flight, and its two
identities. The generation is the pre-incremented counter above the index's
six bits, so the first batch is generation 64 and 0 is never issued.
Generation 0 is the moved-from handle's sentinel. The op id is the next count
above the index's six bits, with the index below. The per-rank vectors of the
state at that index are re-sized to `replicas()`. Their capacity is what the
previous batch at that index left, so a settled engine allocates nothing. The
`Batch<T>` the caller gets carries the generation and presents it on every
call. `batch_of` reads the index off the generation's low bits and resolves
it while the state's generation agrees, or throws `batch-state`,
"register batch handle is stale". `open_batch` adds "register batch is closed"
once the batch completed or was abandoned.

### 2. The operations are queued: `batch_read` / `batch_write` / `batch_cas` → `claim_batch_rank`

`claim_batch_rank` refuses three things, each `batch-state`:

- a rank at or above `replicas()`: "register batch rank out of range";
- an issued batch: "register batch is issued";
- a rank that already carries an operation: "register batch already has an
  operation for this rank".

Then it records the kind and counts it in `queued`. A write copies its value
into `operands`. A cas copies `expected||desired` there, at
`operands_offset(rank, value_size)`, one `cas_payload_bytes(value_size)` per
rank. A message-plane cas whose two operands exceed `MAX_VALUE_SIZE` is
refused (`ConfigError`, `payload-too-large`) and its claim undone. A
message-plane operation on this node's own rank is served here, without a
packet. A read copies the slot into `results`; a write copies the value into
the slot; a cas copies the slot into `results`, then swaps when the compare
held. Then `mark_succeeded`.

### 3. The batch is issued: `batch_await_async`

The blocking `await` is this plus a loop (step 10).
`batch_await_async(generation, required_successes, on_complete, timeout)`
refuses a second await (`batch-state`, "register batch already awaited") and a
`required_successes` above `queued`; the second refusal closes the batch, since
it could never be satisfied. On the message plane, `check_silence` reads the
register's outstanding requests first (step 8). Then `needs_unreachable`: when
the successes the batch still needs exceed what its reachable, unanswered ranks
can give, the batch fails now. The dead rank is recorded (`lost_quorum`,
`unreachable`), and nothing is sent or posted. Otherwise every queued operation
is issued before anything is decided: `post_one_sided` on the one-sided plane,
`send_batch_pending` on the message plane. A single node issues nothing. A
throw out of the issue closes the batch and propagates. With a backend,
`arm_batch_timers` arms the index's deadline (when given) and, on the message
plane, its retransmission cron at `retransmit_interval`: the measured interval,
or `RegisterOptions::retransmit` before the first sample. Both timers are
`LOW_POWER`, because the frame that answers wakes the loop through the backend's
descriptor. A single node arms no timer, since nothing is coming. Last,
`check_completion`: a batch whose self operations already satisfied
`required_successes` completes here, after its remote operations went out.

### 4. On the wire: `send_batch_pending` → `send_to`

`send_batch_pending` walks the ranks. A rank with no operation, already
answered, this node's own, or dead on the message plane
(`is_dead(rank, Plane::MESSAGE)`) is skipped. Nothing is sent to a replica
marked unreachable. The others get one message each: `READ` with no body,
`WRITE` with the value, `CAS` with `expected||desired`. The first send of a
rank's request stamps `first_sent[rank]`; a later send marks the rank
retransmitted and counts it. The register's clock for the rank,
`asked_at[rank]`, starts at this send when it is zero or older than the rank's
last frame (step 8). `send_to(peer, type, reg_id, op_id, detail, value)` takes
a packet of the backend, sets the frame header's tag to the tag of
`RegisterHeader`, fills the header and the body, and sends it. The header
carries the kind, the plane this node's register lives on (0 message, 1
one-sided), the id, the body length, the op id and `detail`.

```text
frame header (8) │ RegisterHeader (24): version reserved type plane │ reg_id │ value_bytes │ op_id │ detail │ body (value_bytes bytes)
```

### 5. At the replica: `handle` → `refuse_mismatched_request` → `serve_primitive`

`handle` reads the header and takes the two kinds that name no register first.
A `PROBE_ACK` goes to `note_probe_answer`. The return is counted when the
answer is what took the replica back, and counted stale otherwise. Every other
frame notes its sender alive (`note_alive`). The rank's last-frame stamp is
set, which answers every register's request older than it. When the engine's
own mark stands on the rank, the mark is cleared and the flag true again, said
at INFO. A frame of any kind is life. A `PROBE` is answered with a `PROBE_ACK`
by every node that has the routine.

Then `handle` finds the register; an id this node never created is counted
(`m_unknown_register`) and dropped. `refuse_mismatched_request` looks at a
request whose plane or value size is not this register's. Such a request names
another register under the same id. A serving node answers `ERROR` with its
size in `detail` and its plane in the header; a CLIENT answers nothing; the
request is dropped either way. `body_bytes_of` says what the kind carries:
nothing for `READ`, `WRITE_ACK`, `ERROR`, `PROBE` and `PROBE_ACK`; one value
for `READ_REPLY`, `WRITE` and `CAS_REPLY`; two for `CAS`. A `READ_REPLY` or
`CAS_REPLY` of another length goes to `fail_batch_by_mismatch` (step 6); any
other frame of another length is garbage, dropped. A truncated frame, whose
body is shorter than its header says, is dropped. A request goes to
`serve_primitive`.

`serve_primitive` is two halves. `answered_without_executing` says whether
the request is done without running it:

- A CLIENT serves nothing.
- A one-sided register is never served by the message path, because its state
  is its word.
- Otherwise the exactly-once guard decides. The replica's entry for this
  (client, register), when one exists, gives the verdict of
  `ReplyCache::check(op_id, reg_id)`. `DROP` for an op id below the cached one
  or 0: an op the client already finished. `REPLAY` for the cached op on the
  cached register: the cached reply is re-sent and nothing is re-executed. A
  cas is not idempotent, and a replayed write would resurrect an overwritten
  value. `EXECUTE` otherwise.

`execute_primitive` runs the rest. A `READ` is answered from the slot and
never cached. A `WRITE` installs its bytes, caches a `WRITE_ACK`, and replies
**from the cache**. A `CAS` caches the prior bytes with the swapped flag in
`detail`, swaps when the compare held, and replies from the cache. The order
execute, cache, reply means a send that throws leaves the cache primed for the
retransmission.

### 6. Back at the client: `handle` → `take_reply`, or `fail_batch_by_mismatch`

The reply reaches the client's `handle` the same way. A `READ_REPLY` or
`CAS_REPLY` of another length, or an `ERROR`, goes to
`fail_batch_by_mismatch`. `batch_for_reply` reads the state the op id's low six
bits index and takes the batch there only if it holds that op id, is active and
is on that register. Otherwise the reply is stale and counted: a batch that
ended, completed, or never existed. A sender the batch posted nothing
unanswered to cannot fail it (`posted_to`; counted as stale). Otherwise the
replica's size and plane are recorded as the batch's `mismatch`, and an
awaiting batch completes with `false`.

A reply of the right length goes to `take_reply`:

- `batch_for_reply` again.
- The sender's member rank is translated to its replica rank. A member that
  hosts no replica cannot answer, so its reply is dropped.
- The reply's kind is matched against the operation posted at that rank, since
  a replayed answer is whatever kind the cached op was. An already-answered
  rank is ignored.
- The value is kept for a read or a cas.
- A reply to a request sent once samples the rank's round trip
  (`sample_round_trip`).
- `mark_succeeded`, then `check_completion`.

### 7. The one-sided way: `post_one_sided` → the plane → `on_one_sided_completion`

On the one-sided plane the batch posts instead of sending. It walks every rank
with an operation that is not dead on this plane
(`is_dead(rank, Plane::ONE_SIDED)`: the flag, or the retirement bit).
`post_query`, `post_write` or `post_cas` calls the plane's `post_read`,
`post_write` or `post_cas` on the replica's word. This node's own rank
goes over the loopback pair. The post returns the landing slot it owns; the batch
records it in `landing_slots[rank]` and counts it in `posted`. That slot is what the
completion is matched against. A rank whose landing ring is exhausted
(`landing-ring-exhausted`: four operations towards it abandoned and still in
flight) is skipped for this batch and logged at WARNING. Any other throw out
of a post propagates.

The completion arrives through the backend's drain, from whichever call
dequeued it, as `on_one_sided_completion(completion)`: the landing slot, the
kind, and whether the device reported success. A slot no batch in use owns is a
straggler. The engine ignores it and the backend frees it. Otherwise the slot
is forgotten (it answers once) and counted in `resolved`, and
`rank_of_landing_slot` names the rank. A failed completion retires the rank on
the one-sided plane for the run (`retire`, said at WARNING); the backend marked
the peer unreachable before the handler ran. The rank resolves without a
success. A successful read or cas harvests the landing word into `results`. A
write's landing word holds this node's own operand, so it is not read. Then
`mark_succeeded` and `check_completion`.

### 8. The timers: `on_retransmit`, `on_deadline`

The retransmission cron fires on the message plane while the batch awaits.
Its interval, `retransmit_interval`, is the slowest live replica's
`srtt + 4·rttvar` clamped between the register's floor and ceiling, or the
ceiling before any sample. After every tick the cron is re-armed at
`backed_off_interval`: the estimate doubled once per retransmission of the
batch, never above the ceiling. A tick does three things.

First, `check_silence` reads the register's outstanding requests, as every
issue does too. The register's clock for a rank, `asked_at`, starts at a first
send or a retransmission since the rank's last frame, `m_last_frame`. A rank
the register asked and that stayed silent for `give_up_after` ceilings is
struck. Two strikes at least a ceiling apart mark the rank unreachable with the
engine's mark (`give_up`). One strike is not enough. The first may be this
loop's own stall, and the poll between two events a ceiling apart delivers what
arrived meanwhile. `give_up` says so once at WARNING, counts it, and arms the
probe cron. Every `DEFAULT_RETRANSMIT` a `PROBE` goes to every replica the
engine's mark stands on; the cron stops when no mark is left.

Second, `needs_unreachable`: a replica marked unreachable since the issue
fails the batch now, with the rank.

Third, `send_batch_pending` re-sends what is still unanswered, counting the
retransmission per rank; the replicas replay. The reply intake samples a
rank's round trip only for a request sent once (`sample_round_trip`, Karn's
rule). The estimator is Jacobson's. The first sample seeds the mean, and half
of it the variance; a later sample moves the variance by a quarter and the
mean by an eighth.

The deadline timeout completes the batch with `false`; a late reply then
fails the active gate of `batch_for_reply` and is counted stale. Both are the
index's timers and read the index's state, so a timer of an ended batch (a state
at generation 0, or not awaiting) does nothing.

### 9. Completion: `check_completion` → `complete_batch`

`check_completion` on an awaiting batch has three outcomes.
`required_successes` reached: `complete_batch(batch, Outcome::SUCCEEDED)`. On
the one-sided plane, every post resolved short of them: `lost_quorum`, then
`complete_batch(batch, Outcome::FAILED)`. On a single node, where every
operation was served inline, `complete_batch(batch, Outcome::FAILED)` when the
successes were not met, since nothing is coming. `complete_batch` marks the
batch done, records the outcome, closes it, and runs the callback **last**.
`close_batch` stops the timers, takes no more operations, awaits or answers,
and frees the register when the batch is the one open on it. The callback may
end the batch (destroy its handle), so the batch is not touched after it.

### 10. The blocking await: `batch_await`

`batch_await(generation, required_successes, timeout)` is `batch_await_async`
with a callback that records the outcome, then `m_loop.step()` for as long as
the callback has not run. Every frame goes through the full routine chain. This
node keeps serving as a replica, the application's routines keep running, and
every timer fires. From inside a callback of the loop the step throws
`LogicError` (`reentrant-step`) and the batch is closed. What a failed batch
throws depends on the cause. A replica's `mismatch` is `ConfigError`
(`register-mismatch`) naming the register, the replica and both shapes. A lost
quorum is `EnvironmentError` (`peer-unreachable`). Its message names the
replica when one was marked unreachable: "register batch needs replica R at
position P, which is unreachable". Otherwise it counts: "register batch lost
its quorum: only N of M replicas completed". Without a fault the result is
returned: `true` at the successes, `false` at the deadline.

### 11. The end: `end_batch`

The `Batch<T>` destructor calls `end_batch(generation)`, a no-op for a
moved-from handle's 0 or a batch already ended. The batch is closed, its state
set to generation 0 and its index freed; its op id and its landing slots are
forgotten with it. A one-sided post still in flight stays in flight. The
backend's ring identifies its completion by the slot and the slot's
generation, so the drain recognises an operation nobody owns and frees the
slot. A late reply finds no batch for its op id and is counted stale.
`ok(rank)` and `value(rank)` read the batch's results up to that point.

## Where each step is pinned

- The identity spaces and the roles: `tests/unit/runtime/register_role_test.cpp`.
  `MixedClusterSplitsRankSpaces`, `MemberOrderSortsByIpPortTuple`,
  `BatchFanOutTargetsReplicasOnly`, `ReplyFromMemberVotesAtItsReplicaSlot`,
  `ReplyFromClientSenderIsDropped`, `ReplyFromCoHostedTwinVotesAtItsOwnRank`.
  `MemberServesClientRoleSender`, `LocalClientDropsIncomingRequests`,
  `LocalClientSelfThrowsWidWorks`, `LocalClientBatchCompletesOnReply`,
  `EmptyReplicaSetThrowsAtCreate`.
- `create` and the id: `tests/unit/runtime/register_id_test.cpp`;
  `RegisterCollision.TwoNamesWithOneHashAreRefusedAtCreate` in
  `tests/unit/runtime/register_mismatch_test.cpp`;
  `examples/protocols/tests/register_create_test.cpp` (the single node, the
  one-sided gates, a duplicate name).
- The batch rules and the reply intake: `tests/unit/runtime/register_batch_test.cpp`.
  `OneOpPerRankEnforced`, `RankOutOfRangeThrows`, `PeerTablesAreKeyedByPosition`,
  `TwoBatchesInFlightCompleteIndependently`, `AwaitCountsSynthesizedReplies`,
  `AwaitIssuesEveryQueuedRemoteOp`, `AwaitBeyondQueuedOpsThrows`.
  `MisSizedRegisterHandleThrows`, `StaleBatchHandleThrows`,
  `MovedFromBatchHandleIsInert`, `AnUnknownRegisterIdIsRefusedByCode`,
  `AnIdOutsideTheTableIsRefusedByCode`. `StaleReplyIsIgnored`,
  `AnErrorFromAnotherPositionIsIgnored`,
  `AReplyLongerThanItsPacketIsDroppedWithoutAThrow`,
  `AReplyNamingAnEndedBatchsOpIdIsCountedStale`,
  `AReplyNamingAReusedSlotsOldOpIdIsStaleAndTheLiveBatchCompletesOnItsOwn`.
  `AnAbandonedBatchStopsItsTimersAndDropsItsLateReply`,
  `AnUnreachableReplicaFailsTheBatchAtIssue`,
  `ASecondBatchOnOneRegisterIsRefusedByCode`,
  `EndingACompletedHandleKeepsTheNextBatchsRegisterClaimed`,
  `ARegisterCreatedWhileABatchIsOpenLeavesTheBatchsRegisterInPlace`,
  `ASettledEngineAllocatesNothingPerBatch`.
- The timers and the give-up: the same file. `BeforeASampleTheIntervalIsTheCeiling`,
  `TheRetransmitIntervalFollowsTheMeasuredRoundTrip`,
  `ARetransmittedRankGivesNoRoundTripSample`,
  `RetransmissionsBackOffToTheCeiling`. `AReplicaThatNeverAnswersIsGivenUpAfterTheBound`,
  `AGivenUpRankIsSparedWhenTheQuorumCanDoWithoutIt`,
  `AReplicaSlowerThanTheIntervalIsNotGivenUpBeforeTheBound`,
  `ALocalStallIsNotTheReplicasSilence`, `TwoIssuesWithoutAPollBetweenAreOneStrike`,
  `ADeadReplicaIsGivenUpAcrossBatchesThatCompleteWithoutIt`,
  `AReplicaSilentSinceARetransmissionIsGivenUp`,
  `AnotherRegistersBoundDoesNotGiveUpAReplicaItNeverAsked`.
  `AGivenUpReplicaReturnsOnAProbe`, `AFrameFromAGivenUpReplicaTakesItBack`,
  `AMarkTheApplicationMadeIsNotProbed`, `ARetiredRankStaysRetiredOnTheOneSidedPlane`.
- The await and the loop: `AwaitDrivesTheLoop`,
  `AnAwaitInsideARoutineIsRefusedByCode`,
  `AnAwaitInsideADispatchedRoutineIsRefusedByCode`,
  `OnCompleteRunsOnTheLoopThreadAtTheKthSuccess` (the same file).
  `tests/unit/runtime/register_deadline_test.cpp`: the deadline's bound on a
  served and on a silent replica, the give-up on a killed one.
  `RegisterMismatch.AReplicaWithAnotherSizeFailsTheBatchByCode` in
  `tests/unit/runtime/register_mismatch_test.cpp`.
- The replica side: `tests/unit/runtime/register_primitive_test.cpp`: the
  order execute, cache, reply; the two retransmission hazards; one entry per
  (client, register); reads bypass the cache.
  `tests/unit/runtime/register_core_test.cpp` (the verdicts).
  `tests/unit/runtime/register_message_test.cpp` (the header's layout and
  kinds).
- The one-sided plane: `tests/privileged/runtime/register_auto_test.cpp` (the
  gates on a device: `AUTO` takes the word, the message plane for a wider
  value). `tests/privileged/backends/rdma_send_drain_test.cpp` (the one-sided
  completions reaching the engine's handler). The matrix cells
  `registers, one-sided plane` and `registers, one-sided plane, killed replica`.
  The plane's resolution without a device:
  `tests/unit/runtime/register_plane_test.cpp`. The message plane on every
  backend: the `registers, message plane` cells.
