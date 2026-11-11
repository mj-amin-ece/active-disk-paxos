# XDP Architecture

!!! info "Source of truth"
    [`include/xdp/`](https://github.com/swystems/commpass/tree/main/include/xdp): `attach_mode.h`, `compiler.h`,
    `operations.h`, `state_map.h`, `quorum_handle.h`, `programs/program.h`, `programs/dispatcher.h`,
    `programs/subprogram.h`, `programs/subprogs/*` and `gen/*`;
    [`src/xdp/`](https://github.com/swystems/commpass/tree/main/src/xdp), the three embedded programs
    `dispatcher.c`, `probe.c` and `socket_redirect.c` among its sources;
    [`include/backends/xdp_offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/xdp_offload.h).
    Update this page when those files change.

## Introduction

XDP is a programmable data path in the Linux kernel. It runs a BPF program on every frame an interface
receives, right after the driver and before the network stack does its own work on the frame. The program
decides early, before any allocation or copy the stack would make. Its verdict passes the frame up the stack,
drops it, sends it back out of the interface (`XDP_TX`), or redirects it (to another interface, or to an
AF_XDP socket).

XDP programs are written in a restricted C and compiled to BPF bytecode. When the bytecode is loaded, the
kernel's verifier checks it, and the program runs in a sandbox. A program that passes the verifier cannot harm
the system.

## Background

An interface takes one XDP program at a time. Everything an application wants at the hook must therefore live
in that one program, which grows large and hard to change.

[Tail calls](https://docs.cilium.io/en/latest/bpf/architecture/#tail-calls) let a loaded program hand the
frame to another loaded program. The first program never runs again after the call. It cannot act on the
result of the second: there is no branching on its return value and no fallback.

Take three programs. A is attached, B sends an acknowledgement under one condition, C under another. When A
tail-calls B and the condition of B does not hold, C is never asked.

Plain function calls inside one program do what tail calls cannot. A holds the logic of B and of C as two
functions. On a frame A calls the first; when its condition does not hold, A calls the second. The program is
modular and the control stays with A. The price: every function must be known when the program is compiled.
Such a program cannot gain or lose a function at run time, which a long-running process needs.

## Design choices

### Description

The library keeps the function calls and makes the functions replaceable at run time:

- Each network interface has one XDP program, the **dispatcher**. It is one per interface per process too.
  Two instances of one process on one interface share it (`xdp::Dispatcher::shared(ifindex, mode)`, a
  process-wide table keyed by ifindex, reference counted). The last owner detaches it.
- The dispatcher's source is `src/xdp/dispatcher.c`, compiled at build time by clang's BPF target with BTF
  and embedded in the library. It holds sixteen global functions, `program_0` to `program_15`, each a stub
  that returns 0. One `used` word in its `.bss` section says which slots hold a program: bit `i` for slot `i`.
- At run time a BPF program is loaded and told to replace the body of one slot function (`freplace`). A slot
  function returns a verdict. With the `RETURN_NOW` bit set (bit 31) the verdict decides the packet at once;
  without it the chain goes on.
- On every packet the dispatcher reads the `used` word once and calls the slots whose bit is set, in slot
  order. The first verdict that carries `RETURN_NOW` is returned with the bit stripped. When no slot decides,
  the packet goes up the stack (`XDP_PASS`).

The dispatcher can therefore be attached with every slot empty: its `used` word is zero and it calls nothing.
Programs then replace its slots at run time and run on every packet. Control always returns to the
dispatcher, unlike with tail calls, so a later slot is a fallback for an earlier one. A slot can be filled and
emptied while the dispatcher stays attached.

### Implementation

The dispatcher and the sub-programs share one shape: a BPF object opened by libbpf, loaded into the kernel,
its entry function found by name. The base class `xdp::Program` has two constructors.
`Program(gen::CodeBuilder &&builder, std::string_view entry)` builds the C, compiles it through
`xdp::Compiler` and opens the object: the kernel-side routines take this path.
`Program(std::span<const std::uint8_t> object, std::string_view entry)` opens an embedded object as it is:
the dispatcher takes this one. `SubProgram` has the same pair; the AF_XDP redirect uses the second. The
routines' C is generated at run time. The dispatcher and the redirect are C files compiled at build time
(`src/xdp/dispatcher.c`, `src/xdp/socket_redirect.c`), so no compiler is needed to attach the dispatcher or
to run the AF_XDP backend.

The two differ in how they attach. The dispatcher attaches to the interface through a BPF link
(`bpf_link_create` with `BPF_XDP` and the mode's flag). The kernel detaches the program when the link's last
descriptor closes, so a process that dies leaves nothing on the NIC. A sub-program attaches into one slot
through [freplace](https://lpc.events/event/7/contributions/671/attachments/561/992/xdp-multiprog.pdf): it is
loaded as a `BPF_PROG_TYPE_EXT` program whose attach target is the slot function, and
`bpf_program__attach_freplace` returns its link. The `used` word is user space's to keep. `Dispatcher` sets a
slot's bit after the slot's link is attached and clears it before the link is destroyed. A packet therefore
never calls into a slot whose program is not there. `used_word()` reads the word back.

The components, by header under [`include/xdp/`](https://github.com/swystems/commpass/tree/main/include/xdp):

- `xdp::Program` (`programs/program.h`): the base class of every XDP program. It owns the `bpf_object` and
  `bpf_program` handles. The first constructor turns a `gen::CodeBuilder` into loaded bytecode, the second
  opens an embedded object. Both take the entry function's name and look it up in the object
  (`bpf_object__find_program_by_name`), never the object's first program, which a helper landing first would
  be. `name()` reads the entry's name back. The entry is `dispatcher` for the dispatcher, `receive` for the
  three routines and `redirect` for the AF_XDP redirect. The first constructor also adds
  `#define RETURN_NOW (1u << 31)` to the program (`Program::RETURN_NOW_DECLARATION`).
- `xdp::Dispatcher` (`programs/dispatcher.h`): the embedded program (`Dispatcher::embedded_object()`)
  attached to one interface through a BPF link it owns. The attach waits a transient holder out (a probe of
  this process or of another) over the probe's window, then throws `EnvironmentError` (`xdp-attach`). Its `used` word
  is the chain's one read per packet; `used_word()` returns it. The instances of a process share it
  (`Dispatcher::shared(ifindex, mode)` behind `Commpass::xdp_dispatcher()`): one per interface per process,
  taken by the kernel-side routines and by the AF_XDP socket, detached by the last owner. Its sixteen slots
  are the embedded object's functions; no run-time code generates them. It owns its sub-programs.
  `emplace_program<T>(args...)` builds a sub-program, takes the lowest free slot, attaches it and sets the
  bit; the AF_XDP redirect takes the highest free slot (`emplace_afxdp_program(port)`), so it runs last.
  A sub-program is built before its slot is claimed, so a constructor that throws leaves the dispatcher as
  it was. Sixteen slots taken is `ConfigError` (`capacity`).
- `xdp::SubProgram` (`programs/subprogram.h`): the base class of anything that goes into a dispatcher slot.
  It holds the `bpf_link` the `freplace` attach returns. Its generated-code constructor rewires every map
  with a `reuse_fd` to that descriptor (`operations::reuse_map`). `Dispatcher::remove(slot)` clears the
  slot's `used` bit (the chain stops calling it), destroys the link with the program, frees the slot and
  steps the slot's generation. A handle compares its own generation to the slot's
  (`Dispatcher::generation_of`, `holds(slot, generation)`); `program_in_slot(slot)` and `program_at<T>(slot)`
  reach the program, `LogicError` (`slot-state`) when the slot holds no routine.
  `SubProgram::checked(condition, updates, tag, packet_size, state_size)` is the validation every routine
  runs before any code is generated.
- `xdp::Receive` (`programs/subprogs/receive.h`): the sub-program behind
  [`Commpass::receive_kernel`](../api.md#receive_kernel), and behind `ack_kernel`, which is `receive_kernel`
  with `ReceiveAction::RETX`. It emits the C generated from a `meta::Condition`, a `meta::Updates` and a
  `ReceiveAction`.
- `xdp::Quorum` (`programs/subprogs/quorum.h`): the sub-program behind
  [`Commpass::quorum_kernel`](../api.md#quorum_kernel). Its map holds the rounds, mmapable; a round is a key,
  an open flag, a done flag, a tally and one bit per cluster position. A frame's round is a key expression
  over its payload (`meta::Expression("0")` for the one-round form); its entry is `key % rounds`. The tally
  counts distinct sender positions. The frame that brings a round's tally to `min_quorum` runs the updates
  and passes; every other matching frame is dropped. A greater key claims an entry and resets it; a smaller
  key is late and counts nothing. A threshold of 0 or a table of 0 rounds is `LogicError` (`bad-argument`).
  `xdp::QuorumHandle` (`quorum_handle.h`) is what `quorum_kernel` returns: a value naming the slot and its
  generation. It reads the rounds through the map's mmap, at a stride of the round struct's size padded to eight
  bytes. `reset()` zeroes every round, `tally(key)` reads one, `remove()` detaches the program, and
  `valid()` says whether the handle still names a quorum. A stale handle throws `LogicError`
  (`stale-quorum-handle`).
- `xdp::Timeout` (`programs/subprogs/timeout.h`): the sub-program behind
  [`Commpass::timeout_kernel`](../api.md#timeout_kernel). It owns a `bpf_timer` in its own map, declared in
  the generated C so that libbpf creates it at load with BTF. The kernel refuses a timer in a map made by a
  plain `bpf_map_create`, and refuses `BPF_F_MMAPABLE` on a timer-bearing map. Where the kernel runs
  `SEC("syscall")` programs (`xdp::syscall_programs_supported()`), the registration arms the timer once
  through `bpf_prog_test_run_opts` (`Timeout::arm`). Elsewhere the first matching packet arms it and the
  registration logs a WARNING. Every matching packet runs the packet updates and re-arms the timer; the
  expiry callback runs the state-only updates and re-arms itself, so a continued silence fires once per
  window. The arrival path and the timer are one sub-program. A `DROP` verdict carries `RETURN_NOW` and ends
  the chain, so a matcher in one slot would starve a re-arm in a later one.
- `xdp::SocketRedirect` (`programs/subprogs/socket_redirect.h`): the embedded sub-program
  (`src/xdp/socket_redirect.c`, `SocketRedirect::embedded_object()`) the AF_XDP backend attaches, one per
  instance. Its port is a word of the object's read-only data, set before the load
  (`bpf_map__set_initial_value`). A frame of this process (`is_commpass_frame` over the port) is redirected
  into the AF_XDP socket of the queue it arrived on. The object's XSK map, keyed by `rx_queue_index`, has
  one entry per queue a NIC can have (`MAX_QUEUES`, 64). The redirect's verdict carries `RETURN_NOW`; any other packet
  returns `XDP_PASS` without it and the chain goes on. Each socket registers itself in the map under its
  queue (`redirect_map_fd()`). An instance re-created on the port finds its program in place.
- `xdp::StateMap` (`state_map.h`): the BPF map of one offloaded state, a one-entry mmapable array of the
  state's bytes. The facade creates it when the first kernel-side routine that names the state's type is
  registered; before that the state is plain memory. The facade then maps the state's memory onto the map's
  pages at the same address, so the handle `create_state<T>` returned stays valid. The programs bind to it by
  descriptor (`reuse_fd`), which libbpf duplicates, so the map outlives the handle while a program holds it.
  One map per state type, shared by every routine that reads the type.
- `xdp::Compiler` (`compiler.h`) and the `xdp::gen::*` utilities (`gen/`): they turn a `CodeBuilder`
  (snippets, functions, maps) into compilable BPF C and then into an object. A rejected program is kept under
  the store's `rejected/` directory and named in the error (`xdp-compile`). The store's key is the source and
  the compile flags, not the compiler's version, so a hit needs no clang. A miss on a node without clang
  throws `ConfigError` (`compiler-missing`), and the facade names the routine's user-space twin.
- `xdp::probe_support` (`attach_mode.h`): the attach-mode probe. Its program is `src/xdp/probe.c`, compiled
  by clang's BPF target at build time and embedded (`cmake/embed_bytes.cmake` through the one CMake function
  `commpass_embed_bpf`, which the dispatcher and the redirect share). It is attached and detached in each
  mode, best first, to learn the best mode an interface takes.
- `backends::XdpOffload`
  ([`include/backends/xdp_offload.h`](https://github.com/swystems/commpass/blob/main/include/backends/xdp_offload.h)):
  the XDP implementation of the offload seam, the one the facade hands a `RoutineSpec`. It emplaces the
  sub-program, returns the handle (`OffloadHandle`, or `xdp::QuorumHandle` for a quorum: the slot and its
  generation) and removes by it. The UDP and AF_XDP backends lend one from `Backend::offload()`; a single node
  holds one directly; RDMA has none. `accepts` refuses nothing today.

Every kernel-side routine's condition and updates are validated before any code is generated. A member of a
type other than the payload, or one past the payload's size or the state's, throws `ConfigError`
(`dsl-field`; [DSL](../programming-model/dsl.md)). How the C is generated is the subject of
[XDP code generation](xdp-codegen.md).
