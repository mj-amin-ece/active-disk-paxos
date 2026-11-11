---
title: commpass
---

# commpass

**commpass** is a C++23 framework for writing distributed-coordination algorithms.
A protocol is written against one class, `commpass::Commpass`, and runs over UDP, AF_XDP or RDMA.
The library discovers the cluster and chooses the backend when the program calls `init`.
A reaction to a message runs in user space as a C++ lambda, or in the kernel as an XDP program.

!!! abstract "What this site is"
    The developer documentation of the library.
    The headers under [`include/`](https://github.com/swystems/commpass/tree/main/include)
    and the tests under [`tests/`](https://github.com/swystems/commpass/tree/main/tests) are the source of truth.
    A page that describes code names its files in a "Source of truth" block.

## Pick your starting point

<div class="grid cards" markdown>

- :material-rocket-launch-outline: **Starting out**

    Install the dependencies with [Installation](getting-started/installation.md).
    Then build and run the smallest example with [Quick start](getting-started/quick-start.md).

- :material-book-open-variant: **Learning the model**

    [Programming model](programming-model/index.md) covers the lifecycle, the backends, the routines and the timers.
    It also covers the registers, the shared state and the DSL of the kernel-side routines.

- :material-api: **Looking up a method**

    [API Reference](api.md) lists every public member of the `Commpass` class and every field of its options.

- :material-cog-outline: **Changing the library**

    [Internals](internals/index.md) covers the memory, the backends, the loop, the XDP programs and the cluster.

</div>

## Why commpass

A distributed protocol such as Paxos is hard to design and harder to make fast.
The network stack of the kernel is a bottleneck for a latency-sensitive protocol.
Kernel-bypass networking, careful waiting and CPU isolation remove it, but each needs specialist knowledge of the host.
commpass makes those choices where it can and exposes the rest as options:

- **A small typed API.** The communication primitives are `send`, `multicast` and `receive`.
  The routines are `ack` and `quorum`, and the timers are `cron` and `timeout`.
- **Kernel-side routines.** `receive_kernel`, `ack_kernel`, `quorum_kernel` and `timeout_kernel` take a condition and updates written in a small DSL.
  The library generates an eBPF program from them and attaches it at the XDP hook.
- **Registers.** `create_register<T>` gives read, write and compare-and-swap on the slot of one replica.
  The operations run over messages on every backend, or one-sided on RDMA.
- **A backend chosen for the cluster.** The registry picks the first of RDMA, AF_XDP and UDP that every node supports.
  `Options::backend` names one instead.
- **One thread.** Every routine, timer body and posted task runs on the thread inside `run()`, so they share data without locks.
- **System configuration.** `Options::system` sets the isolation of the cores, a floor under the loop's wait and the NIC queues.

## How commpass works

1. `Commpass::init` describes the local node on one interface.
   Given a peer list, it runs one discovery round, in which the nodes exchange records of what each supports.
2. Every node chooses the backend from the same records, so every node reaches the same choice.
3. The program registers its routines, timers, states and registers.
4. `run()` enters the loop.
   The loop hands each received frame to the routines of its payload type and runs each due timer.
5. A kernel-side routine handles its frames at the XDP hook.
   Such a frame reaches user space only when the routine passes it on.

The kernel-side routines need a backend with an offload plane: UDP and AF_XDP have one, RDMA has none.
[Programming model](programming-model/index.md) explains each step.
[Backends → Beyond OS bypass](programming-model/backends.md#beyond-os-bypass) says what else the project means by a backend.

## Where things live

| Path | Contents |
|---|---|
| `include/` | The public headers. The umbrella header is [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h). |
| `src/` | The implementation, in the same tree as `include/`. `src/xdp/*.c` are the BPF programs compiled at build time. |
| `examples/` | One program per top-level `.cpp` file, built as `build/<preset>/examples/<name>`. See [Examples](examples.md). |
| `examples/protocols/` | The protocol cores and the headers the examples share, with their tests. |
| `examples/clean/` | The short programs of the paper on the current API. |
| `examples/backends/` | The io_uring example backend, built when liburing is found. |
| `tests/` | The Google Test suites of the library: `tests/unit/` and `tests/privileged/`. [Tests](reference/tests.md) lists every file. |
| `algos/` | The pseudocode and the papers of the algorithms: failure detectors, VR and Multi-Paxos, shared-memory registers. Read-only. |
| `vm/` | The Vagrantfile of the four-node test cluster. See [Test VM](getting-started/test-vm.md). |
| `cloudlab/` | The CloudLab profile, the presets, the inventory generator and the scenario matrix. See `cloudlab/README.md`. |
| `ansible/` | The plays that provision, build and run a cluster, and the Electrode baseline. See `ansible/README.md`. |
| `analysis/` | The measurement and check tooling, one directory per tool with its README. |
| `tools/` | Scripts the tests and the plays call, and under `ci/` the container of the workflow's environment. |
| `cmake/` | The package config template and the script that embeds the BPF objects. |
| `docs/internal/` | This site. `mkdocs.yml` at the repository root sets `docs_dir: docs/internal`. |
| `justfile` | The task runner. `just` lists the recipes. |
| `build_*.sh` | Wrappers that configure and build the `debug` and `release` presets. |
| `toolchain.cmake` | The pinned compiler, `g++-13`, and the warning flags with `-Werror`. |
| `.github/` | The workflow that runs `just check`. |

## Source-of-truth note

When a page disagrees with the library, the library is right.
Change the code and its page in the same commit.
[`AGENTS.md`](https://github.com/swystems/commpass/blob/main/AGENTS.md) at the repository root maps each topic to its page and its files.
