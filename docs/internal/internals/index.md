# Internals

!!! info "Source of truth"
    The headers and sources each page names in its own source-of-truth block.
    This index lists the pages.

These pages are for someone who changes the library.
Each names the headers and sources it describes, and those files are the final truth.
For the API a protocol uses, start with [Programming model](../programming-model/index.md).

The pages, in the order of the navigation:

- [Memory & buffers](memory.md): which buffer types exist, how `BufferedArena` lays out the slots of a backend, and what holds a state.
- [Network types](net.md): how `Frame`, `Packet`, the headers, the addresses and `Socket` represent a message.
- [Backend implementations](backends.md): how the UDP, AF_XDP and RDMA backends are built, down to the UMEM, the rings and the queue pairs.
- [The backends, step by step](backends-walkthrough.md): what each backend does to send one frame and to receive one.
- [The loop, step by step](loop-walkthrough.md): what one iteration of `runtime::Loop` does with the posted tasks, the timers, the poll and the wait.
- [The engine, step by step](engine-walkthrough.md): what happens to one register operation between `batch` and `await`.
- [The path of a message](message-path.md): which file owns each step from a protocol's `send` to a peer's routine.
- [Adding a backend](adding-a-backend.md): what a backend must provide, from its kind and its registry entry to its conformance tests.
- [XDP architecture](xdp.md): why an interface carries one dispatcher, and how the routines attach into its slots with `freplace`.
- [XDP code generation](xdp-codegen.md): how a condition and its updates become a BPF program through `CodeBuilder`, the snippets and the `Compiler`.
- [Cluster & systems](cluster.md): how `Cluster`, `LocalSystem` and `RemoteSystem` model the nodes, and how the discovery round fills them.
- [NIC features](nic.md): what the library reads from a NIC and from the kernel, such as flow steering and the XDP attach mode.
- [Serialization](serialization.md): what `BinarySerializable` requires and how each record is laid out on the wire.
- [CPU & isolation](isolation.md): what each `IsolationLevel` moves, how `Placement` chooses the cores, and what the `CGroup` wrapper does.
- [Logging](logging.md): how to set the level and emit a message through the `Logger`.
- [Concurrency model](concurrency.md): which thread runs what, what another thread may call, and how long a reference stays valid.
- [Exceptions](exceptions.md): every `throw` of the library with its code and what to do about it.

## Layers {#layers}

The headers form nine layers, and an include points only to its own layer or to a lower one.
`analysis/layering/check_includes.py` enforces the rule in `just check` and as a pre-commit hook.

1. `utils/`, `mem/`: the leaves.
2. `net/`: addresses, headers, packets, frames, sockets.
3. `system/`: interfaces, CPUs and cgroups, the kernel, the cluster.
4. `discovery/`: the bootstrap round.
5. `meta/`: the DSL, the shared state, the kernel verdict.
6. `xdp/`: code generation, programs, the dispatcher, the attach probe.
7. `backends/`: the interface headers, and one private directory per backend: `udp/`, `afxdp/`, `rdma/`.
8. `runtime/`: the loop, the routines, the timers, the registers.
9. `commpass.h`, `commpass/options.h`, `src/commpass.cpp`: the facade.

The check holds two more rules.
Layers 8 and 9 include of layer 7 only `backends/backend.h`, `backends/registry.h` and `backends/one_sided.h`.
`include/commpass.h` includes only what its signatures need.

The allow-list of the check is empty: no include crosses a layer upward.
The register engine reaches the one-sided plane through the `OneSided` capability, never through the header of a backend.
A received frame names its sender by position, so the network layer needs nothing from the system layer.
[`analysis/layering/README.md`](https://github.com/swystems/commpass/blob/main/analysis/layering/README.md) describes the check.
