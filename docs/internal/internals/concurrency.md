# Concurrency & lifetime model

!!! info "Source of truth"
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)
    (`Commpass::run`, `stop`, `step`, `post`),
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h),
    [`include/runtime/loop.h`](https://github.com/swystems/commpass/blob/main/include/runtime/loop.h) /
    [`src/runtime/loop.cpp`](https://github.com/swystems/commpass/blob/main/src/runtime/loop.cpp),
    [`include/runtime/async/timer_handle.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/timer_handle.h),
    [`include/system/cpu/placement.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/placement.h),
    [`include/system/cluster.h`](https://github.com/swystems/commpass/blob/main/include/system/cluster.h),
    [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h),
    [`include/utils/logger.h`](https://github.com/swystems/commpass/blob/main/include/utils/logger.h).

This page consolidates the lifetime and thread-safety rules scattered
across the per-topic pages. Treat it as the authoritative reference when in
doubt.

## One thread: the loop's

An instance runs on **one thread**: the one inside `Commpass::run()`, or the
one calling `Commpass::step()`. The instance owns a `runtime::Loop` that
holds the routine table, the timers, the posted work and a wake descriptor.
The facade's `run()` is a prologue, run once per instance, and then
`Loop::run()`. The prologue constructs the `Placement` from the
configuration in force and applies it: with
`SystemConfiguration::isolation_level != NONE` the loop's thread is pinned
to the first of the instance's cores. It then places the configured queue's
interrupt (when `queues` names one queue; a set of several places
none). It holds the power state under `power_level == HIGH_THROUGHPUT`. It
hands the loop the power level as the floor under its idle wait. There is no
thread per `cron` or `timeout`: a timer is an entry of the loop's table, run
on the loop thread in deadline order.

| Work                              | Runs where                                   | When                                                                                                           |
|-----------------------------------|----------------------------------------------|----------------------------------------------------------------------------------------------------------------|
| Communication primitives and routines (`receive`, `ack`, `quorum`) | The loop thread, inside `Backend::poll`. | Per frame, at most `Loop::MAX_POLL` (8) frames per iteration, each frame's whole chain before the next frame. |
| `cron` and `timeout` bodies       | The loop thread.                             | When due, in deadline order, at most one run of a cron per iteration (a late cron rebases to now + interval).  |
| Posted tasks (`post`)             | The loop thread.                             | At the start of the next iteration, in posting order.                                                          |
| Kernel-side routines              | The kernel (XDP), not this thread.           | Per frame, before user space sees it.                                                                          |

**Several instances in one process**: each has its own loop, its own thread
rule, its own port. What is process-wide, and how it is kept safe:

- the logger's level: an atomic, the last `init` wins;
- the XDP probe's cache: a mutex, taken to read or record a result and
  released while probing;
- the dispatcher table: a mutex held through the attach, one dispatcher per
  interface shared by the process's instances, detached by the last
  owner's deleter;
- the isolation hold: an atomic; one instance per process may hold it, and
  a second is refused at its `run()` with `ConfigError` (`isolation-in-use`);
- libbpf's printer: installed once (`std::call_once`).

Two instances over the loopback exchange frames as two nodes do
(`examples/pingpong.cpp --pair` is a cell of the matrix). AF_XDP binds one
socket per queue of its set. Two instances over one interface need steering
and disjoint sets (one process per queue set, decided from the records), and
are refused otherwise.

One iteration (`Loop::step`): the posted tasks, the due timers, up to eight
frames dispatched through the routine table. When nothing happened, a wait
until the nearest deadline, the caller's timeout or an event. The wait is by
the [wait mode](../programming-model/timers.md#wait-mode). The loop reads the
most demanding armed timer's policy and its idle policy, which is the
backend's own raised to the power level.
A `HIGH_THROUGHPUT` timer or idle policy makes the loop spin: RDMA under the
default power level, any backend under `HIGH_THROUGHPUT`. A `BALANCED` idle
policy spins the grace (`Options::balanced_grace`, 200 µs) and then blocks:
UDP and the io_uring example, or AF_XDP under the `BALANCED` level. Otherwise
the loop blocks in `ppoll(2)` over the wake descriptor and the backend's
readiness descriptor. The iteration, function by function, is
[The loop, step by step](loop-walkthrough.md).

Frames are dispatched one at a time, on the loop thread, and that is the
design. A routine runs to its end with no lock on the protocol's state, and
one sender's frames are handled in the order they arrived. A thread per frame
was tried and removed
([issue #21](https://github.com/swystems/commpass/issues/21) has the history).
Waking another thread costs about what the whole fast path costs, and the
routines of a protocol share its state. Work too heavy for the loop goes to a
thread of the program's own, which posts its result back with `post`. A node
that needs more than one core is a different design, one loop per queue,
which the library does not have yet.

## What may be called from another thread {#thread-model}

The thread model:

- From **any thread**: `Commpass::stop()`, `Commpass::post(task)` and the
  `async::TimerHandle` methods (`arm`, `reset` and `stop` post themselves to
  the loop; `armed` and `elapsed` read atomics). A signal handler may call
  `stop()`: an atomic store and an `eventfd` write.
- From **the loop thread only**: everything else. The loop thread is the
  first thread that ran or stepped the loop, for the loop's life; before any
  has, any thread is (the single-threaded setup). Everything else is the
  registrations (`receive`, `ack`, `quorum`, `cron`, `timeout`,
  `create_register`) and `step()` itself. It is also the backend's
  methods (`send`, `broadcast`, `multicast`, `poll`) and those of the
  capability objects: `RemoteMemory::write` and `read`, the posts and the word
  verbs of `OneSided`. And the register primitives.
- Checked, in every build, where it is cheap (one atomic load). `step()`,
  `run()`, `cron()` and `timeout()` from a thread other than the loop's,
  inside an iteration or between two, throw `LogicError` (`off-loop-thread`).
  `step()` from inside a routine, a timer body or a posted task throws
  `LogicError` (`reentrant-step`). The backend's methods are **not
  checked**: a backend holds no loop, so the check would couple the two for
  one atomic load per send. The `tsan` preset is what catches a send from
  the wrong thread.

A program that wants its own loop calls `step(timeout)` instead of `run()`
(`pingpong`, the register engine's blocking `await`). A program that wants
work done on the loop thread from elsewhere posts it.

## Reference and lifetime rules

### Stable for the life of the `Commpass` instance

- `Commpass::cluster()`, `Commpass::local_system()`,
  `Commpass::xdp_dispatcher()`: the underlying objects live behind the
  instance's one pointer (`Commpass::Impl`). References stay valid until the
  instance is destroyed, and survive a move of the instance
  (`tests/unit/facade/single_node_test.cpp`,
  `IsMovableAndItsReferencesSurvive`).
- `Cluster::remote(position)` and `Cluster::remotes()`: the records are
  filled during discovery and never mutated afterwards. `Cluster::add_remote`
  is only called by the bootstrap round (`discovery::discover`). The one
  exception is the reachable flag, an atomic set by a failed completion, the
  register engine or the application. References to `RemoteSystem` are
  stable for the life of the instance.
- `Backend &` returned by `Commpass::backend()`: owned by a `unique_ptr`
  inside `Commpass::Impl`. Stable.
- `async::TimerHandle` returned by `Commpass::cron` and `timeout`: a value
  naming an entry of the loop's timer table, which never relocates and lives
  as long as the instance. A handle must not outlive its `Commpass`.
- `backends::OffloadHandle` and `xdp::QuorumHandle` from the `*_kernel`
  registrations: a value naming the routine's slot and its generation. It
  must not outlive its `Commpass`; dropping it keeps the routine.

### Callback-scoped only

- `net::Frame<>` references handed to a routine (or to a `FrameSink` of
  `Backend::poll`) reference backend-owned memory. They are **invalid the
  moment the callback returns**, unless the routine took the frame
  (`frame.take()`): the `net::Held` it returns keeps the slot, and its
  destructor releases it. The release is **the loop thread's**: a `Held`
  destroyed on another thread does not release the slot, since the pools of
  the backend are the loop thread's. It is counted in
  `stats().leaked_releases`, said at WARNING when it happens, and summed in
  the exit line. A `Held` must
  not outlive its `Commpass`: one that outlives its backend releases nothing
  and says so at WARNING, and the backend's destructor says how many slots
  were still held. If you need the bytes on another thread, copy them.
- Same for the `mem::ViewBuffer` passed to a `discovery::exchange` callback
  (a view into the round's receive buffer).

### Owned by the user

- `std::shared_ptr<SharedState>` from
  [`Commpass::create_state<T>()`](../api.md#create_state): the handle shares
  the state's memory with the instance, and the last owner runs `~T` and
  unmaps. The programs the dispatcher holds keep their own reference to the
  map, so a kernel-side routine keeps working whether or not the handle is
  kept. The handle may outlive the instance.

## Thread-safety verdicts

### Backend

`Backend::send`, `RemoteMemory::write`, `broadcast` and `poll` are **not
internally synchronised**, and need not be. Every caller is the loop thread:
a routine, a timer body, a posted task, the program between `step()` calls.
The arena, the UMEM pool and the landing ring are the loop thread's.
So is the release of a taken frame's slot (`net::SlotOwner::release`):
honoured on the thread that delivered the frame, counted from any other. A
program that must send from another thread posts the send
(`Commpass::post`), which runs it on the loop thread at the next iteration.

### Cluster

`Cluster::add_remote` is single-threaded by construction: it is called only
by the bootstrap round (`discovery::discover`), from `init`. The other
accessors (`remote`, `find_remote`, `remotes`, `local`, `self`, `position`)
read state that does not change after discovery, and are safe from any
thread.

`discovery::run_round`, and so `discovery::discover` and
`discovery::exchange`, is **synchronous and not concurrency-safe**: it binds
the identity port for the duration of the call. Run it from one thread at a
time. In practice it runs during `init` and the construction of the RDMA
contexts.

### Placement

`commpass::system::Placement` is a member of the instance, constructed in
the prologue of `run()` from the configuration in force. Two holds sit
beside it: `irq_holds` (the interrupt affinities moved) and `power_hold`
(the latency request and the governors). All are driven by the instance's thread and
destroyed in reverse declaration order after the loop: the power hold, the
interrupts, then the placement. The placement restores the pinned thread's
affinity and the cgroups, and releases the hold. The prologue runs once per
instance and whole or not at all: a refusal undoes what it applied and the
instance stays reconfigurable. The one process-wide fact, which instance
holds the isolation, is an atomic (`Placement::isolation_held()`); a second
holder's `run()` throws `ConfigError` (`isolation-in-use`).

### Logger

The level of `commpass::Logger::get()` is an **atomic**: every `init`
applies its `Options::log_level`, two instances' inits may overlap, and the
last writer wins. Its output is not synchronised: the library's own calls
are the loop thread's, and a program logging from its own threads
interleaves its output with them. See
[Logging → Threading](logging.md#threading).

### The XDP probe's cache

`xdp::probe_support` keeps one result per interface for the process behind
a mutex. The mutex is taken only to read or record a result, never while
probing: a probe sleeps through a transient busy. Two instances probing one
interface at once both probe and record the same result. The interface's
support is probed once per instance, on the first decision that needs it,
and kept on its `NetworkInterface`. The dispatcher's attach
(`Dispatcher::shared`, under the table's lock) waits a transient holder out
over the same window as the probe, and records its mode for the probe. A
probe that meets this process's own dispatcher (the other order of the two
threads) returns that mode at once instead of waiting the window out.

### Timers and the handle

Timer bodies run on the loop thread, serially with the routines: nothing a
body touches needs synchronisation against them. The handle is the one
object usable from another thread (above); its mutating methods post, so
their effect is visible at the loop's next iteration.

### Register operations (`registers::Register<T>`) {#register-operations}

A register's primitives (`read`, `write`, `cas`, and the `Batch` they are
built on) are **blocking calls that step the loop** while they wait. They
follow the loop's thread model, and more strictly, because a blocking
`await` is a `step()`:

- **Call them from the loop thread, outside a callback**: the main thread
  before `Commpass::run()`, or a program driving the loop with `step()`
  itself. An `await` from inside a routine, a timer body or a posted task is
  a re-entered step and throws `LogicError` (`reentrant-step`). The
  asynchronous form, `await_async`, is for exactly that place: its
  completion callback runs on the loop thread, and several batches may be in
  flight at once.
- While a **message-plane** `await` steps the loop, the full routine chain
  runs on every frame. The node keeps serving as a replica *and* keeps
  serving the application's routines. Those routines must not themselves
  issue blocking register operations.
- The **one-sided plane** completes through the backend's one send-queue
  drain, which runs from `poll` on the loop thread. The plane's completion
  handler, installed by the engine, resolves the batch's ranks. A batch may
  **return with posts still in flight**. A completion names its
  [landing slot](backends.md#landing-rings); the engine matches it against
  the batch that holds the slot. A slot no open batch holds is a straggler
  the backend frees, never read as the next batch's result.
- **A message-plane replica's state** is mutated only on the loop thread.
  That state is the register's raw byte slot and the engine's `ReplyCache`
  entry, one per (client, register). It changes on the receive path
  (`Engine::execute_primitive`, once `answered_without_executing` has
  filtered the stale and the repeated requests), or in-process for an
  operation aimed at this node's own rank. That is why it needs no
  lock and no CAS: execute-then-cache is a plain sequential update, atomic by
  construction.
- **One-sided replica state is not**. The register *is* an 8-byte word in
  the RDMA atomic plane, and remote NICs mutate it with hardware CAS while
  this node's CPU is elsewhere. The engine never touches the word from the
  CPU: the local replica is reached through the **loopback self queue pair**
  (`post_read_atomic_self`, `post_cas_atomic_self`,
  `post_write_atomic_self`). Do not read or write a one-sided register's
  word from the CPU. A one-sided register is never served by the message
  path either, so its slot stays untouched.

### State (the `T` from `create_state<T>`)

The same memory is mapped in user space and read and written from
kernel-side eBPF programs. Commpass adds **no synchronisation**. Strategies
and trade-offs are in
[Shared state → Synchronisation](../programming-model/state.md#synchronisation).

## What runs where after `run()`

```text
                      Commpass::run()
                            │
               the prologue, once per instance:
                 Placement::apply (the loop's core, when asked),
                 the queue's interrupt placed, the power state held,
                 the loop's wait floor set
                            │
                            ▼
  Loop::run():  while (!stopped) step():
    drain the posted tasks                    // in posting order
    run the due timers                        // deadline order; a cron re-arms itself
    backend.poll(8, routines)                 // each frame's whole chain, in turn
    nothing happened? wait by the wait mode   // ppoll on the wake + readiness descriptors, or spin
  then the tasks posted before stop()
```

Three classes of work coexist, serially on the one thread:

- **Periodic**: crons fire at their interval, independent of packets.
- **One-shot**: timeouts fire once, `duration` after their last arm.
- **Reactive**: routines fire in response to packets.

A burst of eight frames delays a due timer by their dispatch
(microseconds): a due timer waits for at most one batch of `Loop::MAX_POLL`
frames.

## Shutdown

The orderly way out is `Commpass::stop()`: it sets a sticky flag and writes
the loop's wake descriptor. A loop blocked in `ppoll(2)` returns at once and
a spinning one sees the flag at its next check. `run()` returns after the
tasks posted before the stop; a task posted after it is dropped and counted.
`stop()` is safe from any thread, from a callback and from a signal handler,
idempotent, and a no-op on a moved-from instance. A `stop()` before `run()`
makes `run()` return at once.

The other way out is an exception. A condition the loop cannot recover from
is an `EnvironmentError` out of the backend: the socket closed under it
(`socket-io`), a completion queue that cannot be polled (`verbs-poll`). Such
a condition, or an error out of a callback, propagates out of `run()` and
**leaves the loop stopped**. A later `run()` returns at once instead of polling a dead
backend, and the destructors below run as after a `stop()`. A `step()`
keeps its own contract: an iteration on request, so a caller that steps a
stopped loop still runs the posts, the timers and a poll, and never waits.
The conditions the loop *does* survive (a refused send, a failed completion,
a receive in error) are counted, not thrown
([Backends → Conditions and the counters](../programming-model/backends.md#conditions-and-the-counters)).

Returning from `run()` or exiting the process (`SIGINT`, `SIGTERM`, normal
`exit`) destructs, in the reverse declaration order of `Commpass::Impl`:

1. The registers' engine (it uninstalls its completion handler), then the
   loop (its timers, its queue, its descriptor; no thread to join). Then the
   states: their maps closed, a handle keeps its memory. Then the backend:
   the AF_XDP sockets close and the steering rule is removed before the
   dispatcher, whose redirect program they refer to, goes. Then a single
   node's XDP offload, and this instance's share of the XDP dispatcher (the
   link is closed with the last share). Then the cluster, the power hold and
   the interrupts. Last the placement: the cgroups restored, the isolation
   hold released.
2. Static destructors run: the process-wide tables (the probe cache, the
   dispatcher table, the libbpf printer) hold nothing that needs restoring;
   the cgroups are the placement's, restored in step 1.

If isolation is enabled, `kill -9` and segfaults skip the destructors of
step 1 and leave the cgroups in their isolated state. Recovery is by hand:
`cgdelete` of the `commpass` cgroup, then `cpuset.cpus` restored on the
cgroups the level moved (`user.slice` under BALANCED; `system.slice`,
`init.scope` and `machine.slice` too under HIGH_PERFORMANCE). Avoid
`kill -9` for long-running isolated deployments. See
[CPU & isolation → Caveats](isolation.md#caveats).

## Cross-references

- The handle and the wait modes: [Timers](../programming-model/timers.md).
- The iteration, function by function: [The loop, step by step](loop-walkthrough.md).
- Routine ordering inside one packet: [Programming model → Communication primitives and routines](../programming-model/communication.md).
- The registers' threading contract in context: [Registers](../programming-model/registers.md#threading-contract).
- CPU isolation flow: [CPU & isolation](isolation.md).
- The backends' receive contract: [Backend implementations](backends.md#receive-contract).
- The thread per frame that was removed, and why: [issue #21](https://github.com/swystems/commpass/issues/21).
