# Timers: cron and timeout

!!! info "Source of truth"
    [`include/utils/policy.h`](https://github.com/swystems/commpass/blob/main/include/utils/policy.h),
    [`include/runtime/async/timer_handle.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/timer_handle.h),
    [`include/runtime/loop.h`](https://github.com/swystems/commpass/blob/main/include/runtime/loop.h),
    [`include/runtime/async/thread.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/thread.h),
    [`include/runtime/async/types.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/types.h),
    [`include/system/cpu/isolation.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/isolation.h).

The two timer primitives, `cron` (periodic) and `timeout` (one-shot), are
registered through [`Commpass::cron`](../api.md#cron) and
[`Commpass::timeout`](../api.md#timeout). A timer is an entry of the
instance's event loop, `runtime::Loop`, run on the loop thread with the
routines. There is no thread per timer, and nothing to synchronise between a
timer body and a routine. A wait policy decides how the loop idles while the
timer is armed.

```cpp
namespace commpass::async {
  using Duration   = std::chrono::nanoseconds;
  using SteadyTime = std::chrono::steady_clock::time_point;   // what deadlines are made of
  inline constexpr SteadyTime NEVER{};                        // the point that stands for "never"
}
```

`Duration` is `nanoseconds`; any `std::chrono` unit converts implicitly.
`NEVER` is the clock's epoch, the value of a default-constructed `SteadyTime`.
A timestamp keeps it until its event happens, and no reading of the clock
equals it.

## Policy

```cpp
enum class Policy { HIGH_THROUGHPUT, BALANCED, LOW_POWER, AUTO };
```

A timer's policy says how precisely it must fire, and therefore how the
loop may wait while it is armed. The loop's [wait mode](#wait-mode) is the
most demanding of three policies: the armed timers', the backend's
[idle policy](../internals/backends.md#receive-contract) and the power level.

| Policy           | What the loop does while this is the most demanding armed timer     | Pick when                                  |
|------------------|----------------------------------------------------------------------|--------------------------------------------|
| `HIGH_THROUGHPUT` | Spins: polls the backend between checks of the deadline; never blocks. | Intervals under 100 µs; precision dominates. |
| `BALANCED`       | Blocks for three quarters of the time to the deadline, then spins to it. | Intervals from 100 µs to 10 ms.          |
| `LOW_POWER`       | Blocks in `ppoll(2)` until the deadline or an event.                 | Coarse intervals; CPU share matters.       |
| `AUTO`           | Resolves to one of the above by the interval, at registration.       | The default when unsure.                   |

A backend declares one too (`Backend::idle_policy`, the
[receive contract](../internals/backends.md#receive-contract)): how the loop
waits for its frames when nothing else is due. `HIGH_THROUGHPUT` spins
(RDMA). `BALANCED` keeps the loop polling for a grace after each event
before it blocks (UDP, and the io_uring example backend). The grace is
`Options::balanced_grace`, 200 µs by default (`Loop::DEFAULT_GRACE`): the
order of a round trip through the kernel's UDP stack. A request-reply
exchange is thus served by polls, and an idle node blocks within the grace.
`LOW_POWER` blocks at once (AF_XDP, which keeps the contract's default). The
RDMA backend's idle policy is the `power_level` that `init` was given when
that is not `AUTO`, and `HIGH_THROUGHPUT` otherwise.

The power level, when not `AUTO`, is a floor under the backend's idle policy.
`run()` hands it to the loop, which waits by the more demanding of the two.
`HIGH_THROUGHPUT` makes every loop spin, and `run()` then also holds the
cores' power state. `BALANCED` gives an AF_XDP loop the grace. `LOW_POWER`
raises nothing
([CPU & isolation → The power level](../internals/isolation.md#power-level)).

Every deadline is on the **steady clock**: NTP slews the system clock,
which can fake or hide an expiry. The loop keeps deadlines rather than
intervals, because a periodic job must not add its body to its period
(below).

`AUTO` uses `choose_policy`, defined with `resolve` in
[`include/utils/policy.h`](https://github.com/swystems/commpass/blob/main/include/utils/policy.h).
The header is in the lowest include layer, so a backend can name a policy:

```cpp
if      (interval < 100us)  return Policy::HIGH_THROUGHPUT;   // SPIN_BELOW
else if (interval < 10ms)   return Policy::BALANCED;         // BALANCE_BELOW
else                        return Policy::LOW_POWER;
```

??? example "Per-policy benchmark numbers"

    [`examples/policies.cpp`](https://github.com/swystems/commpass/blob/main/examples/policies.cpp)
    runs a cron on a loop of its own for each policy at intervals of
    `10us`, `100us`, `1ms`, `10ms`, `100ms` and `1s`. It prints the mean
    overshoot of the period, absolute and as a share of the interval;
    `--per-run-ms` sets the length of each run. Run it on your target machine
    to size the trade-off (no root needed):

    ```sh
    ./build/debug/examples/policies
    ```

## The loop {#the-loop}

`runtime::Loop` (`include/runtime/loop.h`) is what `Commpass::run()` runs
and `Commpass::step()` drives one iteration of. It owns the routine table,
the timer table, a posted-work queue and a wake descriptor (an `eventfd`).
One iteration (`step(timeout)`):

1. runs the tasks posted since the last iteration, in posting order;
2. runs the timers whose deadline has passed, in deadline order. A cron
   re-arms itself at `deadline + interval`, rebased to `now + interval` when
   it is late; a timeout stays in the table disarmed;
3. polls the backend for up to eight frames (`Loop::MAX_POLL`), each
   dispatched through the routine table before the next. When the last poll
   emptied the backend and the wait mode is `BLOCK`, the poll is skipped:
   the loop blocks first and polls when the readiness descriptor says so. On
   UDP that is two syscalls per message (the block, the receive) instead of
   three;
4. when none of that did anything, waits by the [wait mode](#wait-mode)
   until the nearest deadline, `timeout` or an event. A frame that ends the
   wait is delivered by the same iteration (`true`); a deadline or a wake
   returns `false`.

`run()` is `step()` until `stop()`, then the tasks posted before the stop.
`stop()` sets a sticky flag and writes the wake descriptor from any thread.
A blocked iteration returns at once and a spinning one sees the flag on its
next check; after `stop()` an iteration never waits. `post(task)` runs
`task` on the loop thread at the next iteration, from any thread (one
unbounded queue). A task posted after `stop()` is dropped and counted
(`dropped_posts()`).

The thread model: the thread inside `run()` or `step()` is the loop thread.
`stop()`, `post()` and the handle's methods may be called from any thread.
`step()`, `cron()` and `timeout()` from another thread while the loop runs
throw `LogicError` (`off-loop-thread`). `step()` from inside a routine, a
timer body or a posted task throws `LogicError` (`reentrant-step`). See
[Concurrency → What may be called from another thread](../internals/concurrency.md#thread-model);
the iteration, function by function, is
[The loop, step by step](../internals/loop-walkthrough.md).

### The loop's wait mode {#wait-mode}

When an iteration did nothing, the loop waits. It reads two policies: the
most demanding armed timer's, and its idle policy, which is the backend's own
raised to the power level. The most demanding of them names the wait mode:

| Most demanding policy | Wait mode  | What the loop does                                                                                                   |
|-----------------------|------------|----------------------------------------------------------------------------------------------------------------------|
| `HIGH_THROUGHPUT`      | `SPIN`     | Polls the backend (`poll(8)`) between checks of the deadline, the stop flag and the posted queue; never blocks.         |
| `BALANCED`            | `BALANCED` | A BALANCED **idle policy** spins for the grace (`Options::balanced_grace`, 200 µs by default) first, then waits as the timers say. A BALANCED **timer** blocks for three quarters of the time to its deadline, then spins to it. |
| `LOW_POWER`            | `BLOCK`    | Blocks in `ppoll(2)` over the wake descriptor and the backend's readiness descriptor until the deadline or an event.    |

A backend without a readiness descriptor can only be spun on. The RDMA
backend's idle policy is `HIGH_THROUGHPUT` under the default power level, so
a loop over RDMA spins with or without timers. `LOW_POWER` in `Options::system`
makes it block on the receive queue's completion channel, and `BALANCED`
makes it poll for the grace first.
UDP's is `BALANCED`: the loop keeps polling for the grace after each event.
The messages of a request-reply exchange are caught by polls instead of
costing one wake-up each, and a node with nothing more coming blocks within
the grace. A replica that slept between the messages would pay one wake-up
per message. AF_XDP's is `LOW_POWER`: it blocks at once, and before it blocks
an iteration whose last poll emptied the backend does not probe it again. A
due timer shares the thread with the receive side: a burst of eight frames
delays it by their dispatch, at most one batch (`Loop::MAX_POLL`).

The power level, when not `AUTO`, raises a less demanding idle policy to
itself. Under `HIGH_THROUGHPUT` a UDP or AF_XDP loop spins too, and under
`BALANCED` an AF_XDP loop polls for the grace before it blocks. `LOW_POWER` is
the least demanding policy and raises nothing: a UDP loop keeps its grace
([CPU & isolation → The power level](../internals/isolation.md#power-level)).

## The handle {#the-handle}

`Commpass::cron` and `Commpass::timeout` return an `async::TimerHandle` by
value:

```cpp
class TimerHandle {                 // include/runtime/async/timer_handle.h
 public:
  void arm(Duration after);         // (re)arm: fires once after `after` (a timeout) or every `after` (a cron)
  void reset();                     // arm again with the last duration, whether or not it has fired
  void stop();                      // disarm; the entry stays, reset() brings it back
  [[nodiscard]] bool armed() const;
  [[nodiscard]] Duration elapsed() const;   // since the last arm or reset
  [[nodiscard]] bool valid() const noexcept;// false for a default-constructed handle
};
```

- A handle names an entry of the loop's timer table. The entry lives as
  long as the instance, so a handle must not outlive its `Commpass`. A
  default-constructed handle names nothing: every operation throws
  `LogicError` (`stale-timer-handle`), and `valid()` returns false.
- From the loop thread, or while no thread has yet run or stepped the loop,
  the methods apply at once. From another thread while the loop runs, `arm`,
  `reset` and `stop` post themselves to the loop (a detector's self-kill
  thread may stop a timer). `armed` and `elapsed` read the entry's atomics.

## Cron

```cpp
template<typename Function, typename... Args>
  requires std::invocable<Function &, Args &...>
async::TimerHandle Commpass::cron(Duration interval, Policy policy, Function &&function, Args &&...args);
```

Runs `function(args...)` every `interval` on the loop thread. The arguments
are bound at registration with `std::bind_front`, so they are copied into
the timer (wrap one in `std::ref` to share it). Armed at registration: the
first run is one interval later.

The period is the interval, whatever the body costs: the entry keeps an
absolute deadline on the steady clock and advances it by `interval` when it
runs. A body longer than the interval does not catch up: the next deadline
is rebased on now. A cron runs at most once per iteration, so a posted task
or a frame between two runs is still served.

```cpp
auto instance = Commpass::init("lo");
instance.cron(100ms, async::Policy::BALANCED, [] {
  cout << "Timestamp: "
       << chrono::system_clock::now().time_since_epoch().count() << endl;
});
instance.run();
```

## Timeout

```cpp
template<typename Function, typename... Args>
  requires std::invocable<Function &, Args &...>
async::TimerHandle Commpass::timeout(Duration duration, Policy policy, Function &&function, Args &&...args);
```

Fires `function(args...)` once, `duration` after the arming, on the loop
thread. Armed at registration; the handle re-arms it. `reset()` restarts
the same duration whether or not it has fired, `arm(after)` starts a new
one, `stop()` disarms it. The arguments are bound like `cron`'s.

```cpp
auto commpass = Commpass::init("lo");
async::TimerHandle deadline = commpass.timeout(1s, async::Policy::LOW_POWER, [] {
  cout << "fired" << endl;
});
// elsewhere, on any thread
deadline.reset();   // restart the deadline; fires 1s from now
```

A heartbeat watchdog registers the timeout, stops it until the first
heartbeat and resets it on every one (`examples/fd.cpp`,
`--detect lib-timeout`).
[`examples/timeout.cpp`](https://github.com/swystems/commpass/blob/main/examples/timeout.cpp)
resets one from a cron.

## Recipes

=== "Heartbeat watchdog"

    Reset the timer on every heartbeat ack. If the peer goes silent,
    the timeout fires after `period` and you can react.

    ```cpp
    async::TimerHandle deadline = instance.timeout(2s, async::Policy::LOW_POWER,
        [&] { logger.warning("peer silent"); });

    instance.ack<Heartbeat>(
        std::true_type{},
        [&](net::Position, Heartbeat &) { deadline.reset(); });
    ```

=== "Periodic broadcast"

    Pick `BALANCED` for sub-millisecond intervals where you still want
    the loop to block part of the time.

    ```cpp
    instance.cron(500us, async::Policy::BALANCED, [&] {
      Heartbeat hb{ ++seq };
      backend.broadcast(/* ... */);
    });
    ```

=== "A loop of your own"

    When you do not have a `Commpass` (as in
    [`examples/policies.cpp`](https://github.com/swystems/commpass/blob/main/examples/policies.cpp)),
    construct a `runtime::Loop` without a backend and run it:

    ```cpp
    runtime::Loop loop{nullptr};
    (void) loop.cron(interval, async::Policy::BALANCED, [&] { /* … */ });
    (void) loop.timeout(2s, async::Policy::LOW_POWER, [&] { loop.stop(); });
    loop.run();
    ```

=== "Work from another thread"

    Post it; it runs on the loop thread at the next iteration.

    ```cpp
    std::thread([&] { instance.post([&] { backend.send(peer, msg); }); }).detach();
    ```

=== "Pin work yourself"

    Skip `IsolationLevel` entirely and pin the current thread by hand:

    ```cpp
    async::this_thread::assign_cores({3, 5, 7});  // cpu_set_t = {3,5,7}
    auto cores = async::this_thread::get_cores(); // verify
    ```

    `assign_cores` reports a refused set: a core the host does not have, or
    an empty set, is `EnvironmentError` (`isolation`, "Failed to set thread
    affinity"); it never no-ops. A binary that runs on isolated and
    non-isolated hosts alike reads `get_cores()` first.

## Everything runs on the loop thread

- A cron body, a timeout body, a routine and a posted task run on the one
  loop thread, in turn. A body may call anything of the facade and the
  backend, arm or stop any timer including its own, and `stop()` the
  instance. Nothing it touches needs synchronisation against the routines.
- A body must not pump the loop (`step()`, a blocking register `await`):
  that is a re-entered step, and it throws `LogicError` (`reentrant-step`).
- With `SystemConfiguration::isolation_level != NONE`, the `run()` prologue
  pins the loop thread to the instance's first core: the configured
  `cores`, or the ones chosen by topology. See
  [Internals → CPU & isolation](../internals/isolation.md).
- `async::this_thread::assign_cores` and `get_cores`
  (`runtime/async/thread.h`) pin and query the calling thread over
  `system::CPU`. The `run()` prologue pins the loop's thread through the
  same `CPU` calls, and a program may pin its own threads with them.
