# Quick start

!!! info "Source of truth"
    [`examples/cron.cpp`](https://github.com/swystems/commpass/blob/main/examples/cron.cpp),
    the program this page builds and runs.
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h)
    (`init`, `cron`, `run`, `stop`).
    [`build_debug.sh`](https://github.com/swystems/commpass/blob/main/build_debug.sh)
    and [`CMakePresets.json`](https://github.com/swystems/commpass/blob/main/CMakePresets.json).

Two commands take a clean checkout to a running commpass program.
The first builds the library, every example and the three test binaries: over 1 GB under `build/debug`.
[Installation](installation.md) lists what they need.
[Build & test](build-and-test.md) is the full build reference.

## Build & run

```sh
./build_debug.sh                 # cmake --preset debug, then cmake --build --preset debug
./build/debug/examples/cron      # the smallest example: one node on lo, no root
```

The program registers a 100 ms cron, prints ten ticks and exits:

```
tick 1 at +0.0 ms (jitter +0.0 ms)
tick 2 at +100.0 ms (jitter -0.0 ms)
...
tick 10 at +900.9 ms (jitter +0.9 ms)
10 ticks, mean |jitter| 0.18 ms
```

The numbers differ from run to run.
`--ticks N` sets another number of ticks.

## What just happened

This is the core of
[`examples/cron.cpp`](https://github.com/swystems/commpass/blob/main/examples/cron.cpp),
without the command line and the jitter arithmetic:

```cpp
#include "commpass.h"
#include <chrono>
#include <iostream>

using namespace commpass;
using namespace std::chrono_literals;

int main() {
  int ticks = 0;
  auto instance = Commpass::init("lo");                          // (1)
  instance.cron(100ms, async::Policy::BALANCED, [&] {            // (2)
    std::cout << "tick " << ++ticks << "\n";
    if (ticks == 10) {
      instance.stop();
    }
  });
  instance.run();                                                // (3)
}
```

1. `init` creates the instance on the `lo` interface.
   Without a peer list it is a single node: no discovery runs and no backend is built.
2. `cron` registers a timer that fires every 100 ms.
   Its body runs on the loop thread, the one inside `run()`.
   `Policy::BALANCED` sets how the loop waits between two ticks; see [Timers](../programming-model/timers.md).
3. `run()` enters the loop and returns after `stop()`, which the tenth tick calls.

## Try a small change

Edit `examples/cron.cpp`, run `./build_debug.sh` again and run the program.

=== "Switch the policy"

    Change `async::Policy::BALANCED` to `async::Policy::HIGH_THROUGHPUT`.
    The loop then spins and never blocks, which keeps one core busy.
    Compare the jitter the program prints.

=== "Add a second cron"

    Register a second cron after the first one, before the call to `run()`:

    ```cpp
    instance.cron(300ms, async::Policy::LOW_POWER, [] { std::cout << "second cron\n"; });
    ```

    A cron fires for the first time one period after its registration.
    The program prints `second cron` three times, after ticks 3, 6 and 9, and still stops at tick 10.
    Tick 10 stops the loop one second after the first registration, so a 2 s cron would never fire.
    Both bodies run on the loop thread in deadline order, so they share data without a lock.
    See [Timers → The loop](../programming-model/timers.md#the-loop).

=== "Bind to a real interface"

    Replace `"lo"` with the name of one of the host's interfaces; `ip -br link` lists the names.
    The instance is still a single node, so no discovery runs.
    A name that matches no interface makes `init` throw `EnvironmentError` with the code `no-interface`.
    The example catches the exception at the top of `main`.
    It prints one line on the standard error, with the error's code, and exits with status 1:

    ```
    fatal: no-interface: no interface is named nosuch-if0
    ```

## Next

- [Two processes on one host](two-processes.md): the second step, two processes that exchange messages.
- [Troubleshooting](troubleshooting.md): what a failed start prints and what to do.
- [Build & test](build-and-test.md): the presets, the tests and the checks.
- [Lifecycle](../programming-model/lifecycle.md): what `init` and `run` do.
- [Examples](../examples.md): every program under `examples/` with its command line.
