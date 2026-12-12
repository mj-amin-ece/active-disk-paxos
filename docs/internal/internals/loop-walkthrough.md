# The loop, step by step

!!! info "Source of truth"
    [`src/runtime/loop.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/loop.cpp),
    [`include/runtime/loop.h`](https://github.com/swystems/commpass/blob/main/include/runtime/loop.h),
    [`src/runtime/async/timer_handle.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/async/timer_handle.cpp),
    [`include/runtime/actions/routine_table.h`](https://github.com/swystems/commpass/blob/main/include/runtime/actions/routine_table.h),
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h)
    (the receive contract the poll and the block drive). The facade's `run`,
    `step`, `post` and `stop` in
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)
    forward to the loop. Every function named below is one of theirs. When a
    step moves, this page moves with it.

This page follows one iteration of `runtime::Loop` from the thread rule to
its return. `Commpass::run()` repeats the iteration until `stop()`;
`Commpass::step()` runs it once. The policies, the wait mode and the handle
are the subject of [Timers](../programming-model/timers.md). The thread model
and the lifetimes are the [Concurrency model](concurrency.md). The register
engine drives its batches as the loop's timers and routines. See
[The engine, step by step](engine-walkthrough.md). What a poll does inside a
backend is [The backends, step by step](backends-walkthrough.md).

## What the loop holds

```text
Loop
├─ m_routines         RoutineTable: the routines by payload tag (a tag's receives, then its quorums, then its acks)
├─ m_sink             RoutineSink over it: the FrameSink a poll delivers frames to
├─ m_timers           deque<Timer>: one entry per cron or timeout; it never relocates (a handle points at its entry)
├─ m_due              min-heap of Due{deadline, id, arming}: the earlier deadline first, the lower id among equals
├─ m_armed_policy     the most demanding armed timer's policy, cached
├─ m_armed_count      the armed timers of each policy (LOW_POWER, BALANCED, HIGH_THROUGHPUT), counted at arm, stop and fire
├─ m_posts            the posted tasks: an intrusive stack pushed by any thread with a CAS, taken whole by the loop
├─ m_dropped_posts    the posted tasks that never ran
├─ m_wake_fd          an eventfd: stop() and a post from another thread write it; the block waits on it
├─ m_stop             the sticky stop flag
├─ m_backend          the backend to poll, or null (a single node)
├─ m_backend_policy   its idle policy; m_readiness_fd its readiness descriptor (both read at set_backend)
├─ m_idle_policy      what an idle loop does: the backend's idle policy raised to the power level
├─ m_backend_drained  whether the last poll delivered fewer than MAX_POLL frames
├─ m_grace            the BALANCED grace: DEFAULT_GRACE (200 µs), or Options::balanced_grace
├─ m_power_level      the floor of the wait (AUTO: none)
└─ the thread marks   m_loop_thread (the first thread that ran or stepped the loop), m_inside, m_in_callback

Timer   period · periodic · policy · body · deadline (loop thread only) · arming (a counter)
        armed, armed_at_ns (atomics: what a handle reads from any thread)
```

The block waits on two descriptors: the wake descriptor and the backend's
readiness descriptor. The arming counter is what makes a stale due node
harmless (below). The cached armed policy is refreshed when a timer is
armed, stopped, or a timeout fires, so an iteration scans nothing. The refresh
reads the three armed counts, not the timers. A timer is counted in or out only
when its armed flag changes, so choosing the wait costs the same for any number
of timers.

## One iteration

### The thread rule: `claim_loop_thread` and `release_loop_thread`

`step()` and `run()` begin with a `ThreadClaim`, whose constructor calls
`claim_loop_thread(what)`. The first thread to run or step the loop becomes
its thread for the loop's life. `m_loop_thread` is taken with one
compare-exchange from the default thread id. A call from another thread
throws `LogicError` (`off-loop-thread`), with a message that names the rule.
Then `m_inside` is set with a second compare-exchange. `claim_loop_thread`
returns whether this call set it. When it did, the claim's destructor calls
`release_loop_thread()`, which clears the marker on every way out, a throw
included. A `step()` from inside `run()` finds the marker set and leaves it.

`run()` adds the stopped-on-error rule. An exception out of an iteration,
from the backend or from a callback, sets the stop flag before it
propagates. A later `run()` then returns at once instead of polling a dead
backend ([Concurrency model → Shutdown](concurrency.md#shutdown)).

### `iterate`: no step from a callback

`iterate(timeout)` first refuses a re-entered step. `m_in_callback` is true
while a posted task, a timer body or the routines of a polled frame run. A
`CallbackGuard` sets it for the scope and clears it however the callback
leaves. A `step()` from there throws `LogicError` (`reentrant-step`). An
action, a timer or a posted task must not pump the loop. The asynchronous
forms are for that place.

### The posted tasks: `drain_posts`

The stack is taken whole with one exchange, which leaves an empty stack for
the next push. It is then reversed, since a push puts the newest at the head.
The tasks run oldest first, each under the callback guard. A task that throws
takes its throw out of `step()` or `run()`. The tasks behind it are deleted
and counted in `dropped_posts()`, so the queue is never left half-run and the
throw is the caller's to see.

### The due timers: `run_due_timers`

Nothing happens, and no clock is read, when the heap is empty. A loop without
timers pays nothing per iteration for them. Otherwise the clock is read once
and the heap is popped while its top is due:

- A node whose `arming` is not the entry's current counter, or whose entry is
  disarmed, is skipped. Its timer was stopped or re-armed since. Every `arm`,
  `reset` and `stop` advances the counter and leaves the old node in the
  heap, which is cheaper than removing it.
- A cron is re-armed **before** its body runs, at `deadline + period`. When
  that is not in the future it is rebased to `now + period`. The period does
  not include the body. The counter advances and the new node is pushed; a
  body that re-arms its own entry replaces that node.
- A timeout is disarmed before its body, and the armed policy is refreshed.
  The body may re-arm it (a watchdog that resets itself).
- The body runs under the callback guard.

A late cron therefore runs at most once per iteration and never catches up,
so a posted task or a frame between two runs is still served.

### The poll

One poll is skipped first. When the last poll emptied the backend, nothing
else happened in this iteration, the backend has a readiness descriptor and
`wait_mode()` is `BLOCK`, the iteration does not poll. It blocks first and
polls when the descriptor says so. A UDP replica then pays two syscalls per
message (the block, the receive), not three.

Otherwise the backend is polled for up to `MAX_POLL` (8) frames into
`m_sink`, under the callback guard. The routines a poll dispatches are
callbacks of this loop, and the backend is never polled while a poll is
delivering. `RoutineTable::execute` runs each frame's whole chain before the
next frame. It finds the tag's bucket (the last one, cached, or looked up)
and checks the length once against that bucket's payload size. A frame of an
unknown tag, or shorter than its payload, is counted and dropped before any
routine runs. When the tag has an ack, the frame is marked not takable (the
ack's re-send owns it). Then the receives, the quorums and the acks run in
registration order. A poll that delivered fewer than `MAX_POLL` frames
emptied the backend, and `m_backend_drained` remembers it.

When a task, a timer or a frame happened, the iteration returns `true` here.
A readiness wake whose poll delivered nothing is not an event. Two examples
are a foreign datagram on the UDP socket and a send's own completion on the
io_uring example backend's ring. The loop then blocks again until the
deadline, as it does after an arming that asked for another poll (below).

### The wait: `wait`

When nothing happened, the loop computes the wait's bound. It is the nearest
armed deadline, or the step's `timeout` if that is earlier.
`nearest_deadline` scans the armed entries, since the heap's top may be a
stale node. A past bound is a zero wait. After `stop()` the loop never waits.
How it waits is the [wait mode](../programming-model/timers.md#wait-mode).
`wait` reads two cached policies. One is the idle policy (`m_idle_policy`):
the backend's own idle policy raised to the power level. The other is the
most demanding armed timer's (`m_armed_policy`). Then:

1. A backend without a readiness descriptor, or a `HIGH_THROUGHPUT` policy
   on either side: `spin` to the bound.
2. A `BALANCED` **idle policy**: `spin` for the grace first (`m_grace`,
   `Options::balanced_grace`, 200 µs by default). The grace is the order of
   a round trip through the kernel's UDP stack. The next message of a
   request-reply exchange is caught by a poll, and an idle node blocks
   within the grace. Frames end the wait. When the bound fell inside the
   grace, or a stop or a post ended the spin, the iteration returns and the
   next one decides again. Otherwise on to the block.
3. A `BALANCED` **timer** with a bound: `block_and_poll` for three quarters
   of the time to it (`BALANCED_BLOCK_NUMERATOR` over
   `BALANCED_BLOCK_DENOMINATOR`), then `spin` to it.
4. Otherwise `block_and_poll` to the bound.

The power level reaches the wait through the idle policy. `set_power_level`
and `set_backend` recompute it, so an iteration reads one member and makes no
comparison of its own. `AUTO` sets no floor and the backend's own policy
stands. `wait_mode()` reports the most demanding of the idle policy and the
armed timers' policies. It decides the skipped poll above, and the tests read
it. The RDMA backend also takes the power level as its own idle policy. So
`LOW_POWER` there lowers the wait from a spin to a block, which a floor alone
cannot do.

### `block`

The backend arms its readiness first (`Backend::arm_readiness`). The
arming may report frames that arrived before it (RDMA), or a refused TX
wake-up still pending (AF_XDP). Then the block is skipped and the backend
is marked as to be polled. A pending post or a stop skips the block too.
Then `ppoll(2)` waits over the wake descriptor and, with a backend, its
readiness descriptor, to the bound (a past one is a zero wait), an event or
a signal. A wake is drained. A readiness is acknowledged
(`Backend::acknowledge_readiness`) and the backend marked as to be polled. A
signal (`EINTR`) ends the block as the bound does. A `ppoll` that fails for
another reason is `EnvironmentError` (`loop-descriptor`).

### `block_and_poll`

The block and the poll after it, repeated. A block that ended before any wait
(the arming asked for another poll) or on an event is followed by
`poll_after_readiness`. Frames end the wait with their count. Otherwise a
stop or a pending post ends it with zero, a bound that has passed ends it as
a deadline, and the loop blocks again. So a step bounded by a timeout returns
at its deadline, not at the first such arming and not at a wake that
delivered nothing. While the arming keeps asking and no bound is set,
`ppoll(2)` is never reached and the wake descriptor stays undrained. That is
harmless, because every `wake()` is paired with a post or a stop, which every
round checks.

### `spin`

Poll the backend without blocking, each poll under the callback guard,
until frames arrive, the bound passes, a stop or a post. A stop or a pending
post is checked before each poll. The frames of the first non-empty poll
are the wait's result.

### `poll_after_readiness`

A block that ended on the backend's readiness polls at once, so the
iteration that waited for the frame is the one that delivers it. A block
that ended on a wake or a post has nothing to poll (the backend is still
drained) and returns zero.

The iteration returns `true` when the wait delivered frames, `false` on a
deadline, a wake or a post (the next iteration runs the task).

## From another thread

`stop()` sets the sticky flag and writes the wake descriptor. A blocked
iteration returns at once, a spinning one sees the flag at its next check,
and after it an iteration never waits. `post(task)` pushes the task with a
compare-and-swap. It writes the wake descriptor unless the caller is the
loop thread, whose post is seen before the next wait checks the queue.
After `stop()` the task is dropped and counted.

A `TimerHandle` method from another thread while the loop runs posts its
operation. `arm_timer`, `reset_timer` and `stop_timer` check
`on_loop_thread()` and post themselves. `armed()` and `elapsed()` read the
entry's atomics. A default-constructed handle throws `LogicError`
(`stale-timer-handle`) on every operation; `valid()` returns false instead.

`cron()` and `timeout()` are loop-thread calls; before the loop runs, any
thread is the loop thread. Both call `add_timer(period, repeat, policy,
body, what)`, with `repeat` one of `Repeat::EVERY` (a cron) and
`Repeat::ONCE` (a timeout). It appends the entry, resolves `Policy::AUTO`
by the period and arms it; another thread is refused with `LogicError`
(`off-loop-thread`). The handle carries the loop, the entry's address and
its index.

## `run()`'s end

`run()` is `iterate` until the stop flag, then one more `drain_posts`. The
tasks posted before the stop run, and those posted after it were dropped at
post time. The destructor drops and counts the tasks never run and closes the
wake descriptor; there is no thread to join.

## Where each step is pinned

- The thread rule and the re-entered step: `tests/unit/runtime/loop_test.cpp`
  (`StepInsideARoutineIsRefusedByCode`, `StepInsideATimerBodyIsRefusedByCode`,
  `StepInsideACallbackIsRefusedByCode`,
  `StepFromAnotherThreadWhileRunningIsRefusedByCode`,
  `AnErrorOutOfRunLeavesTheLoopStopped`).
- The posted tasks: `APostFromAnotherThreadRunsOnTheLoopThread`,
  `StepReturnsFalseWhenIdleAndTrueForAPostedTask`,
  `APostAfterStopIsDroppedAndCounted`,
  `APostedTaskThatThrowsDropsAndCountsTheTasksBehindIt` (the same file).
- The timers: `TimersFireInDeadlineOrder`, `ACronRebasesWhenLateAndNeverCatchesUp`,
  `ASlowCronRebasesAndRunsOnceAnIteration`, `ATimeoutRunsOnceAndResetRunsItAgain`,
  `HighRateResetsSuppressATimeout` (the same file).
- The handle: `AHandlesStopPreventsTheRun`, `AStaleHandleThrowsByCode`,
  `AHandleUsedFromAnotherThreadPostsItsOperation`,
  `AHandleUsedFromAnotherThreadBetweenStepsPostsItsOperation`,
  `AHandlesArmedAndElapsedReadFromAnotherThread` (the same file).
- The handle across registrations:
  `tests/privileged/runtime/timeout_handle_test.cpp` (`SurvivesLaterRegistrations`).
- `AUTO` resolved by the interval: `tests/unit/utils/policy_test.cpp`
  (`AutoResolvesByInterval`).
- The wait: `TheWaitModeFollowsTheMostDemandingArmedTimer`,
  `ReArmingAndStoppingTwiceKeepTheArmedCountsCorrect`,
  `ABalancedTimerBlocksThreeQuartersThenSpinsToItsDeadline`,
  `ABalancedBackendKeepsPollingForAGraceAfterAnEvent`, `AZeroGraceBlocksAtOnce`,
  `ThePowerLevelFloorsTheWaitMode` (the same file).
- The skipped poll and the block: `ABlockingLoopDoesNotProbeAnEmptiedBackendBeforeBlocking`,
  `AReadinessWakeWithoutAnEventIsWaitedThroughToTheDeadline`,
  `AStepKeepsPollingUntilItsDeadlineWhileTheArmingAsksForAnotherPoll`,
  `AFrameTheArmingFoundIsDeliveredByTheSameStep`,
  `AnEventWithoutAFrameEndsASpinningStep`, `StopFromAnotherThreadWakesABlockedRun`,
  `AStepWithAPastTimeoutReturnsAtOnce` (the same file).
- The table: `tests/unit/runtime/routine_table_test.cpp` (a tag's routines,
  the length gate, the collision, the cache across a late registration, the
  frame of a tag with an ack).
- The routines' callables: `tests/unit/runtime/actions_lifetime_test.cpp` (a
  short frame under a constant condition, the copied callables).
- On the cluster: the matrix's `pingpong [auto]`, `vr f=1 [udp]` and
  `ukharon ring FD` cells exercise the loop over a backend.
