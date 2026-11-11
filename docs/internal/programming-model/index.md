# Programming model

!!! info "Source of truth"
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h)
    (the catalogue of entries) and the pages this section lists, each with
    its own source-of-truth block.

A commpass program is built from *actions*: the entries of the API. They fall
into five categories: the communication primitives, the routines, the timers,
the register primitives and the system configuration.

A program creates an instance, a `commpass::Commpass` object, with
`Commpass::init`. On the instance it registers the actions that react to an
event:

- `receive`, `ack` and `quorum` react to a **network event**: a frame of
  their payload type that passes their condition.
- `cron` and `timeout` react to a **time event**: an interval or a deadline.

`send` and `multicast` are not registered and are not members of `Commpass`.
They are calls on the backend, `instance.backend()`, like its `broadcast`. A
program makes them when it has something to send. See
[Backends → Communication primitives](backends.md#communication-primitives).

After the registrations, `Commpass::run()` enters the loop of the instance.
The loop runs every due timer and hands every received frame to the
registrations for its payload type. All of that happens on one thread, the
one inside `run()`.

## Read in this order

The section has nine pages. Pages 1 and 2 cover what every program does: the
lifecycle and the choice of a backend. Pages 3 to 7 cover the five categories
of actions. Page 3 has the communication primitives and the routines, and
page 4 their kernel-side forms. Pages 5 to 7 have the timers, the registers
and the system configuration. Pages 8 and 9 cover what a kernel-side routine
is written with: the shared state and the DSL.

1. [Lifecycle](lifecycle.md): `Commpass::init`, peer discovery, backend selection, `run` and `stop`.
2. [Backends](backends.md): what UDP, AF_XDP and RDMA mean here, when each is picked, and how to override the choice.
3. [Communication primitives and routines](communication.md): `send`, `multicast` and `receive` (the communication primitives), then `ack` and `quorum` (the routines). The conditions and the updates are typed C++ lambdas that run in user space, on the loop thread.
4. [Kernel-side routines](kernel-actions.md): `receive_kernel`, `ack_kernel`, `quorum_kernel`, `timeout_kernel`. They run in an eBPF program at the XDP hook of the interface, inside the kernel. The library generates that program from the DSL of page 9.
5. [Timers](timers.md): `cron`, `timeout`, the handle, and the `Policy` that sets how the loop waits.
6. [Registers](registers.md): `create_register<T>()` and the register primitives, which act on one replica each: read, write, compare-and-swap, and the batch. They run over the message plane (every backend) or the one-sided plane (RDMA). The page ends with the CAS-ABD example, which builds a linearizable register from them.
7. [System configuration](system-configuration.md): `Options` and `system::SystemConfiguration`: the backend, the isolation level, the kernel-isolated cores, the power level, the queues, the buffers, the waits.
8. [Shared state](state.md): `create_state<T>()`, the standard-layout requirement, and the eBPF map a kernel-side routine shares the state through.
9. [Condition / Update DSL](dsl.md): `meta::Condition`, `meta::Update`, `meta::Updates`. Format strings that become the C of the eBPF program.

## Mental model

```text
Commpass::init(...)      describe the interface, discover the peers, choose the backend
        │
        ▼
register, on the         receive, ack, quorum                  user space, on the loop thread
instance                 receive_kernel, ack_kernel,
                         quorum_kernel, timeout_kernel         in the kernel, at the XDP hook
                         cron(interval, ...), timeout(d, ...)  on the loop thread
                         create_state<T>, create_register<T>   the shared state, the registers
        │
        ▼
Commpass::run()          the loop, one thread, until stop(); one iteration:
                           1. the posted tasks
                           2. the due timers (cron, timeout)
                           3. backend.poll: each frame to receive, ack, quorum
                           4. when nothing happened, a wait by the loop's wait mode

instance.backend().send(...) and .multicast(...) are calls, not registrations.
The loop thread makes them: from a routine, a timer body, a posted task, or
the program's own code around step(). A register handle's read, write and cas
are calls of the same kind.
```

A kernel-side routine runs in the XDP program attached to the interface,
before the frame reaches a socket. The loop sees such a frame only when the
routine's `meta::ReceiveAction` passes it on.

## Cross-cutting facts

- The `Commpass` object is **not copyable** and **movable**. Its state lives behind one pointer, so a move is a pointer swap and the references its accessors returned stay valid. Construct it through the static [`init`](lifecycle.md#init) factory.
- RDMA cannot run kernel-side routines: its frames bypass the kernel, so no XDP program sees them. Registering one on an RDMA instance throws `ConfigError` (`plane-unsupported`). So does registering one from a process without the privilege to attach XDP programs. See [Backends → Capability matrix](backends.md#capability-matrix).
- The wait policy chosen for `cron` and `timeout` affects timing precision and CPU cost, not correctness. See [Timers → Policy](timers.md#policy).
- Every action registered before `run()` is active when `run()` enters its loop. `run()` returns only after `stop()`: code after `run()` executes only once `stop()` has been called. A timer may also be added from a routine or a timer body, on the loop thread.
- The loop thread is the first thread that ran or stepped the loop, for the life of the instance. Before any thread has, any thread may register. From a thread other than the loop's, `cron`, `timeout`, `step` and `run` throw `LogicError` (`off-loop-thread`). That holds between two `step()` calls and after `run()` returned as well. `stop()`, `post()` and the methods of a timer handle are the calls allowed from another thread. See [Concurrency → What may be called from another thread](../internals/concurrency.md#thread-model).
