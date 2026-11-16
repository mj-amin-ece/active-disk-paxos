# Examples

!!! info "Source of truth"
    - [`examples/*.cpp`](https://github.com/swystems/commpass/tree/main/examples):
      every top-level `.cpp` is a binary `build/<preset>/examples/<name>`.
      The build file is
      [`examples/CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/examples/CMakeLists.txt).
    - [`examples/protocols/`](https://github.com/swystems/commpass/tree/main/examples/protocols):
      the protocol cores and the shared headers, a header-only target.
      Its tests are under `examples/protocols/tests/`.
    - [`examples/clean/`](https://github.com/swystems/commpass/tree/main/examples/clean):
      the short programs of the paper, one binary `build/<preset>/examples/clean/c_*` per `c_*.cpp`.
      Their tests are under `examples/clean/tests/`.
    - [`examples/backends/`](https://github.com/swystems/commpass/tree/main/examples/backends):
      the io_uring example backend, built when liburing is found.

    The head comment of each top-level program says what it shows, how it runs and what it prints.
    This page is the guide over them.

Every program is a complete commpass program.
It calls `init`, registers its routines and timers, then calls `run()` or drives a loop of its own.

The multi-node programs parse their command lines with the same helpers, in
[`examples/protocols/args.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/args.h):

- A peer is `name=ip[:port]`.
- A backend word is `auto` or a registered backend: `udp`, `afxdp`, `rdma`, and `io_uring` when built with liburing.
- A count is decimal digits only.
- A bad word prints the reason and the usage line, and the program returns 1.

An error of the library ends every top-level program the same way.
The program prints `fatal: <code>: <message>` on the standard error and returns 1.
Any other exception prints `fatal: <message>`: a protocol core throws `std::runtime_error` for a cluster it cannot serve.
`fd` prints `fd: <message>` for those.
The helper is `examples::fatal` in
[`examples/protocols/fatal.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/fatal.h).
The short programs under `examples/clean/` do not catch the error.

Every node of a run gets the **same command line**.
A node finds its role from the position of its name in the peer list.

What a program prints for a harness to read is a [record line](reference/records.md).
Every top-level program sets its standard output to line-buffered at the start of `main`.
The lines then reach a log as they are printed.

## The paper's programs on the current API (`examples/clean/`)

These are the short programs behind the lines-of-code table of the paper, written on the current API.

| Program | What it shows | Command |
|---|---|---|
| `c_abd` | the multi-writer atomic register on `registers::Register` and `Batch`, on both planes | `c_abd <iface> <backend> <auto\|message\|onesided> <writers> <readers> <ops> name=ip ...` |
| `c_vr` | the normal case of VR on `receive`, the keyed `quorum` and `send` | `c_vr <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...` |
| `c_ufd_two_sided` | the ring detector on `cron` and `receive` | `c_ufd_two_sided <iface> <backend> <hb_us> <check_us> <run_s> name=ip ...` |
| `c_ufd_onesided_read` | the ring detector on the remote memory of the backend: a local store and a one-sided READ | `c_ufd_onesided_read <iface> <backend> <hb_us> <check_us> <run_s> name=ip ...` |
| `c_fide_onesided_write` | the all-to-all detector as one-sided WRITEs into the memory of every peer | `c_fide_onesided_write <iface> <backend> <hb_us> <check_us> <run_s> name=ip ...` |
| `c_fide_multicast` | the all-to-all detector on one `multicast` per period and a timeout window per peer | `c_fide_multicast <iface> <backend> <hb_us> <timeout_us> <run_s> name=ip ...` |

The two one-sided detectors accept `rdma` or `auto` as the backend word and refuse any other.
The shared scaffolding is in `fd_harness.h` and `vr_harness.h`.
The two detection rules are in `fd_rules.h`.

The programs print the record lines of the full examples: `DSM-RESULT`, `VR-RESULT`, and the `FD-*` lines of a probe.
The register play and the VR play can therefore run `clean/c_abd` and `clean/c_vr` through their `binary` variable.
The tests of the directory are compiled into the protocols test binary.
The [README of the directory](https://github.com/swystems/commpass/blob/main/examples/clean/README.md)
maps each program to the paper's figure it comes from.

## At a glance

| Program | Family | What it shows | Command |
|---|---|---|---|
| `cron` | timers | `Commpass::cron`, the `BALANCED` wait | `cron [--ticks N]` |
| `timeout` | timers | `Commpass::timeout`, `TimerHandle::reset` | `timeout` |
| `policies` | timers | the timing error of the three policies | `policies [--per-run-ms N]` |
| `cpu` | system | `Options::system`, the cores a thread lands on | `cpu [--isolation none\|balanced\|high] [--power auto\|high\|balanced\|low] [--cores a,b-c] [--queues n] [--interface if]` |
| `discover` | system | the bootstrap and the backend the registry picks | `discover <interface> [name=ip ...]` |
| `receive` | communication | `quorum`, `Backend::send`, the readiness handshake | `receive <interface> name=ip name=ip name=ip` |
| `pingpong` | communication | `Backend::send`, `receive`, `ack`, a loop the program steps itself | `pingpong <interface> <iterations> [--backend <backend>] [--verify] [--window N] [--pair \| name=ip name=ip ...]` |
| `passive` | communication | `RemoteMemory::write`, `RemoteMemory::buffer` | `passive <interface> <iterations> name=ip name=ip` |
| `atomic` | communication | the one-sided atomics of `backends::OneSided`, on RDMA | `atomic <interface> name=ip name=ip` |
| `primitives` | communication | the round-trip time of each primitive, one `PRIM-RESULT` line each | `primitives <iface> <backend> <ops> [--power high\|balanced\|low] name=ip name=ip name=ip` |
| `ack_kernel` | kernel-side | `ack_kernel`, the DSL, `create_state` | `ack_kernel <interface> name=ip name=ip` |
| `quorum_kernel` | kernel-side | `quorum_kernel` with a state, and the handle it returns | `quorum_kernel <interface> name=ip name=ip name=ip name=ip` |
| `abd` | registers | `abd::AtomicRegister` on either plane | `abd <iface> <backend> <auto\|message\|onesided> <writers> <readers> <ops> name=ip ...` |
| `abd_message` | registers | the message-plane rendition | `abd_message <iface> <backend> <writers> <readers> <ops> name=ip ...` |
| `abd_onesided` | registers | the one-sided rendition, on RDMA | `abd_onesided <iface> <writers> <readers> <ops> name=ip ...` |
| `register_load` | registers | the serving capacity of the raw register primitives | `register_load <iface> <backend> <message\|onesided> <read\|write\|cas> <one\|self\|spread> <clients> <ops> name=ip ...` |
| `vr` | protocols | VR / Multi-Paxos with the view change, the replication benchmark | `vr [flags] <iface> <backend> <requests> <load> <retransmit_ms> <replicas> name=ip ...` |
| `fd` | protocols | the failure detectors, twenty-four flag sets | `fd <flags> <iface> <backend> <hb> <x> <run_s\|die_after_ms> name=ip ...` |
| `abd_ycsb` | benchmarks | YCSB over a set of registers | `abd_ycsb <iface> <backend> <auto\|message\|onesided> <member\|client> <port> <get_pct> <registers> <zipf\|uniform> <clients> <ops> <warmup> <payload> <dump_dir> name=ip[:port] ...` |
| `abd_classic` | benchmarks | classic ABD on its own wire protocol | `abd_classic <iface> <backend> <port> <servers> <get_pct> <ops> <warmup> <dump_dir> name=ip[:port] ...` |
| `adp_ycsb` | benchmarks | Active Disk Paxos, N operations in flight per client | `adp_ycsb <iface> <backend> <member\|client> <port> <get_pct> <registers> <zipf\|uniform> <ranked\|fast> <outstanding> <ops> <warmup> <payload> <dump_dir> name=ip[:port] ...` |
| `dp_ycsb` | benchmarks | Disk Paxos, N operations in flight per client (the project's bonus) | `dp_ycsb <iface> <backend> <member\|client> <port> <get_pct> <keys> <zipf\|uniform> <outstanding> <ops> <warmup> <payload> <dump_dir> name=ip[:port] ...` |

### The example backend

`examples/backends/` holds a backend, not a program.
The io_uring backend in `examples/backends/io_uring/` carries UDP over an io_uring ring.
The program registers it, so the library has no list to edit.
It is the worked example of [adding a backend](internals/adding-a-backend.md).

CMake builds it when `pkg-config` finds liburing.
The cache variable `COMMPASS_IO_URING` takes `AUTO`, `ON` or `OFF`, and `AUTO` is the default.

A program calls `examples::args::register_example_backends()` before its first `init`.
The call does nothing when the tree was built without liburing.
Every top-level program with a backend word makes the call, and so does every program under `examples/clean/`.
Their `<backend>` word, and the `--backend` flag of `pingpong`, then take `io_uring` too.
The word `auto` never picks it.

Three things exercise it: `tests/unit/backends/backend_conformance_io_uring_test.cpp`,
the `plugin` consumer of `tests/install/`, and the matrix cell `pingpong` on `io_uring`.

## Running them

`cron`, `timeout`, `policies` and `cpu` run on one node and need no peers.
Build, run the binary and read the lines: the program stops its own loop and exits.
The first three need no root.

The rest expect a cluster.
Run the same binary with the same command line on every node, the interface first.
On the [test VM](getting-started/test-vm.md) the interface is `eth1` and the peers are `node1=10.10.0.10 node2=10.10.0.11 …`.

The plays build the peer list from the inventory in version-sorted order.
The same binary therefore runs on the VM and on CloudLab.

| What | How it runs |
|---|---|
| the benchmarks and the smokes | `just vr`, `just ukharon`, `just ukharon-fp`, `just dsm`, `just abd-ycsb`, `just load`, `just pingpong`, `just discover` |
| a multi-node demo | `ansible/commpass/demo.yaml` with its `example` variable |
| a one-node program | `ansible/commpass/single.yaml` with its `example` variable |
| `atomic` | `ansible/commpass/atomic.yaml` |
| `primitives` | `ansible/commpass/primitives.yaml` |

`analysis/milestone/actions.sh` runs the `primitives` play at the power levels `high`, `balanced` and `low`.
The [scenario matrix](https://github.com/swystems/commpass/blob/main/cloudlab/README.md) runs the plays as its cells.

The kernel-side programs attach XDP programs, which needs root.
The isolation of `cpu` needs root too.

!!! tip "Adapting a program"
    No program has its peers compiled in.
    Every multi-node program takes its interface and its `name=ip[:port]` peers on the command line.
    The backend word `auto` leaves the choice to the registry, which prefers RDMA, then AF_XDP, then UDP.
    A program that needs one backend asks for it in its `Options`.

## The timers

`cron` registers a 100 ms cron on `lo`.
It prints each tick with its offset from the first tick and its jitter against the ideal schedule.
The last tick stops the instance, and `main` prints the mean jitter.
`--ticks N` sets the number of ticks, 10 by default.
N is a whole number of at least 1: any other word prints the reason and the usage line, and the program returns 1.

```
tick N at +T ms (jitter J ms)
N ticks, mean |jitter| M ms
```

`timeout` registers a 1 s timeout and a 300 ms cron.
The cron resets the timeout on its first two ticks, so the timeout fires about 1.6 s after the start.
The program prints `reset at +T ms` twice, then `fired after T ms` and `exiting`.

`policies` measures a cron under six intervals and the three policies, on a loop of its own.
Each pair runs for `--per-run-ms` milliseconds, 2000 by default.
The count is decimal digits only: any other word prints the reason and the usage line, and the program returns 1.
The program prints one table row per pair: the mean overshoot of the period, and that overshoot as a share of the interval.
The header is `duration policy mean_error_ns rel_error_pct`, and eighteen rows follow.

What the policies mean is on [Timers](programming-model/timers.md).

## The system

`cpu` shows the isolation path on one node.
With `--isolation balanced|high`, `run()` isolates one core and pins the thread of the loop to it.
The default is `none`.
The program prints the cores the cron body and the main thread landed on:

```
cron on cores C
main thread on cores C
exiting
```

It stops after five ticks.
`--power`, `--cores` and `--queues` set the matching fields of `Options::system`.
`--interface` names the interface for `init`, `lo` by default.

`discover` runs the bootstrap alone.
Every peer discovers the cluster and prints one block per system, then `Picked backend: K`, then exits.
A block holds the addresses, the XDP mode, the AF_XDP and RDMA support, and the position in the cluster.
With no peers the program describes the local system only, which then has no name.

## The communication primitives

`receive` is the smallest multi-node program.
The first peer registers a quorum of two.
The other two peers send it one `Message` each, the third peer a second after the second.
Every node prints `Discovery completed; backend: K`.
The receiver prints `Received packet with a=A and b=B` when the quorum is reached.

`pingpong` is the round-trip probe.
The first peer initiates and counts, and the second echoes every frame back through an `ack`.
Any further peer runs `init`, prints a bystander line and exits.
The program drives the loop itself with `Commpass::step`.

| Flag | Effect |
|---|---|
| `--backend <backend>` | names the backend; without it the library chooses |
| `--verify` | fills each ping with a pattern and checks the bytes of its echo, and that each echo arrives once |
| `--window N` | keeps `N` pings in flight; the default is 1 |
| `--pair` | hosts both parties in one process, as two instances on `<interface>`; it takes no peer words and refuses `--backend afxdp` |

It prints `Discovery completed; backend: K`.
The initiator then prints `Elapsed: …` and `Avg round-trip: …`.
The exit code is 2 on a mismatch, a duplicate, or five seconds without an echo.

`passive` shows one-sided writes.
The first peer writes a counter into slot 0 of the second peer every 100 ms, with `RemoteMemory::write`.
It does so `<iterations>` times.
The second peer polls its `RemoteMemory::buffer` and prints `Received: N` per change.
The program does not name a backend, and the remote memory it needs is on RDMA.

`atomic` is the two-node smoke of the one-sided atomics, and it asks for RDMA.
The first peer idles as the target.
The second peer runs three steps against word 0 of the target:

1. A CAS, a read and a write through the blocking verbs.
2. The posted verbs, the ones the one-sided register plane is built on.
3. Four reads in flight at once.

It prints one line per step: `ATOMIC-SMOKE`, `ATOMIC-BATCH` and `ATOMIC-INFLIGHT`.
A device without one-sided atomics prints `ATOMIC-SMOKE unsupported …` and the program returns 1.

`primitives` times the primitives one at a time, on exactly three nodes.
The first node initiates and the other two respond.
Each primitive runs `<ops>` round trips:

| `primitive=` | The round trip |
|---|---|
| `send` | a send answered by the send of a `receive` routine |
| `send_w8` | the same with eight in flight |
| `ack` | a send answered by the `ack` routine |
| `quorum` | a send to both responders, their acks counted by the keyed `quorum` |
| `ack_kernel`, `quorum_kernel` | the kernel-side twins, when the backend can run kernel-side routines |
| `read`, `write`, `cas` | the one-sided verbs on a word of the first responder, when the backend has one-sided atomics |

Each primitive prints one `PRIM-RESULT` line.
One the program cannot time prints `PRIM-SKIP` with a reason.
`PRIM-DONE` ends the run of the initiator, and the responders serve until they are stopped.
`--power` sets the power level of the instance, `balanced` by default.
The fields are on [Records](reference/records.md#the-baselines-primitives-prim-).

## The kernel-side routines

Both programs ask for AF_XDP and need root.
The DSL of the conditions and updates is on [Condition / Update DSL](programming-model/dsl.md).

In `ack_kernel` the first peer installs an XDP routine that answers any `Message` with `kind == 3`.
The routine rewrites the message to `kind = 2` and `value = 100`, and sets `marker = 3` in its state.
User space is not woken.
The second peer sends one such message and prints `Received packet: 2 100`.

In `quorum_kernel` the first peer installs a kernel-side quorum of two over the same condition.
The second and third peers send one message each, the second peer a second after the third.
At the quorum the kernel rewrites the message, updates the state and surfaces the packet to user space.
The first peer prints `Discovery completed; backend: K` and `Received packet: 2 100`.
It then checks the state and the tally of the quorum handle, and returns 2 when either is wrong.
The fourth peer is a bystander.

## The registers

`abd` is the register benchmark on CAS-ABD, in
[`abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h).
Every node is a replica.
The first `<writers>` peers write, the next `<readers>` read, and the rest only serve.
Every node prints `DSM-READY …`.
A writer or a reader prints `DSM-RESULT …` and `DSM-PEERS …`.

`abd_message` and `abd_onesided` run the same load over the single-plane renditions of the core:
[`abd_message_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_message_core.h) and
[`abd_onesided_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_onesided_core.h).
The first drops the mode word.
The three cores share the word's packing, the algorithm's two rules and the helpers over a set of ranks through
[`abd_shared.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_shared.h).
The second drops the backend word too, because the one-sided plane exists on RDMA alone.
A writer or a reader of either prints `DSM-RESULT …`.

`register_load` measures the raw primitives `abd` is built on.
The first `<clients>` peers run a closed loop of `read`, `write` or `cas`, and the rest serve.
The target word picks the replica of each operation: `one`, `self` or `spread`.
Each client prints `LOAD-RESULT role=c …`.
The mode is `message` or `onesided` with no `auto`, so a run measures one plane.

These four programs and the two benchmarks below sort their latency samples off the loop thread.
The loop keeps serving meanwhile, through `bench::sort_served`.
A client that is also a replica must not hold its loop for long: a writer would read the pause as silence.

The algorithm and the planes are on [Registers](programming-model/registers.md).

## The protocols

`vr` is Multi-Paxos / Viewstamped Replication on the routines of the paper, and the replication benchmark.
The code is in
[`vr_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_core.h) and
[`vr_replica.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/vr_replica.h).

The first `<replicas>` peers are the replicas, and the first of them is the primary of view 0.
`<replicas>` is odd and at least 3.
Every later peer is a client node that runs `<load>` logical clients.

In the normal case the primary sends its `PREPARE`s to the backups.
It tallies the `PREPARE_OK`s through the keyed `quorum`, whose key combines the view and the op number.
The backups answer through `ack`.
Each backup keeps a `timeout` that the messages of the primary re-arm.

The expiry of that timeout starts the view change:

1. The backup multicasts `START_VIEW_CHANGE` for the next view.
2. Keyed quorums elect the primary of that view, which merges the replicas' logs by the VR rule.
3. The new primary multicasts `START_VIEW`, and every replica installs it.

An idle primary sends a `COMMIT` as a heartbeat at a quarter of the view timeout.
A client rotates its retransmission over the replicas and learns the primary from the view of a reply.

| Flag | Effect |
|---|---|
| `--log` | the primary keeps a real append-only log and executes each committed op |
| `--execute-replicas` | every backup appends each accepted op to its own log and applies committed ops too |
| `--commit-broadcast` | the primary sends an explicit `COMMIT` to every backup when the commit point advances |
| `--unicast` | the primary sends its messages as a loop of sends on every backend |
| `--multicast` | the primary sends each message as one multicast on every backend |
| `--view-timeout-ms N` | the silence a backup tolerates before the view change; 2000 by default |

Without `--unicast` or `--multicast` the backend decides.
The primary multicasts when the multicast of the backend is a group that only the members receive.
Otherwise it sends a loop.

Under `--execute-replicas` a replica may hold a commit point above the top of its log after a view change.
It then asks for the missing ops with `GET_STATE`.
The answer is one `NEW_STATE_OP` per entry, at most one window of entries per request.
The replica files them in op order and applies each once.

Three environment variables reach the instance:

- `COMMPASS_UDP_MULTICAST_GROUP=<IPv4 address>` gives the UDP backend a multicast group to join.
- `COMMPASS_RDMA_MULTICAST=off` forces the unicast fan-out on RDMA.
- `AFXDP_UMEM_FRAMES=<n>` sets `Options::afxdp_umem_frames`.

Every node prints a banner with its backend and its flags.
Each client node prints one `VR-RESULT` line.
It prints `VR-CLIENT-TIMEOUT: completed n/requests` to stderr when its watchdog fires, and exits with 2.
A view change is a log line at WARNING, never a field of `VR-RESULT`:

```
vr: view change: view 0 → 1 (primary …, op …, commit …)
```

The matrix cells named `vr f=1, primary killed` kill the first replica during the run.

### The failure detectors (`fd`)

`fd` is one program with twenty-four configurations.
The table is `fd::VARIANTS` in
[`fd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/fd_core.h).
A flag set that is not a row of the table is refused, and the refusal prints the rows.
`--topology`, `--plane` and `--detect` are required.

| Flag | Values |
|---|---|
| `--topology` | `ring`: heartbeat to the successor, monitor the predecessor |
| | `all`: heartbeat to every other node and monitor every other node |
| `--plane` | `send`: a two-sided send |
| | `mcast`: one `multicast` per period |
| | `write`: a one-sided RDMA WRITE of the counter into a slot of the monitor |
| | `read`: a local store that the monitor pulls with `RemoteMemory::read` |
| | `register`: a word register per node, read through a one-op batch |
| | `xdp`: a kernel-side receive that stamps the counter into shared `State` |
| | `xdp-timer`: the whole detector in the kernel, on a `bpf_timer` |
| `--detect` | `freeze`: the counter did not advance across a check window |
| | `deadline`: a deadline on the last arrival or counter change |
| | `read-twice`: the same value on two consecutive reads |
| | `lib-timeout`: the `timeout` of the instance, re-armed through its handle by every heartbeat |
| | `kernel-timer`: the expiry of the kernel timer |
| `--probe` | the false-positive probe: it counts every would-be suspicion and keeps monitoring |
| `--sender` | `single`, the default: the heartbeat cron alone |
| | `threads`: separate crons for the heartbeat and a 100 ms clock-probe channel, which prints `FD-PROBE` |
| `--notify` | `unicast` or `mcast`: how the `FAILURE` notice leaves |
| `--hb-send` | `mcast`: the heartbeat of the `xdp` plane leaves as one multicast |

Without `--notify`, the `write`, `read` and `register` planes multicast the notice and the others send a loop.
A probe never notifies.

The positional words depend on the mode:

| Mode | Positionals | Record lines |
|---|---|---|
| operational | `<hb_ms> <check_ms\|timeout_ms> <die_after_ms>`, fractional milliseconds | `FD-CONFIG`, then `FD-SUSPECT` and `FD-FAILURE-RECV` |
| probe | `<hb_us> <check_us\|timeout_us> <run_s>` | `FD-CONFIG`, `FD-FP-COUNT` every fifth second, then `FD-GAP-HIST` and `FD-FP-SUMMARY` |

An operational detector suspects once and sends the `FAILURE` notice.
A `<die_after_ms>` above zero makes the node kill itself after that delay, and `0` means never.
The `FD-GAP-HIST` line of a probe is a histogram of the gaps between observed counter advances.

The environment sets the rest:

| Variable | Meaning |
|---|---|
| `FD_ISOLATION=none\|balanced\|high` | the isolation level |
| `FD_KERNEL_CORES=ignore\|prefer\|require` | the kernel-isolated cores, read by the probes only |
| `FD_POWER=auto\|high\|balanced\|low` | the power level |
| `FD_CORES=1,2-3` | the cores of the instance |
| `FD_QUEUES=n` | the NIC receive queue steered to the process |
| `COMMPASS_RDMA_MULTICAST=off` | the `mcast` plane on RDMA uses the unicast fan-out |
| `COMMPASS_UDP_MULTICAST_GROUP=<IPv4 address>` | a multicast group for the UDP backend to join |

Each row has a name, and the [records page](reference/records.md#failure-detectors-fd-) lists the record shapes by that name.
The `write` and `read` planes need a backend with remote memory, which is RDMA.
The `xdp` and `xdp-timer` planes need a backend that runs kernel-side routines, which UDP and AF_XDP do.

| Name | `fd` flags | Backend |
|---|---|---|
| `ukharon` | `--topology ring --plane send --detect freeze --sender threads` | any |
| `ukharon_timeout` | `--topology ring --plane send --detect lib-timeout --sender threads` | any |
| `ukharon_st` | `--topology ring --plane send --detect deadline` | any |
| `fide` | `--topology all --plane send --detect deadline` | any |
| `ukharon_passive` | `--topology ring --plane write --detect deadline` | rdma |
| `fide_passive` | `--topology all --plane write --detect deadline` | rdma |
| `ukharon_pull` | `--topology ring --plane read --detect read-twice` | rdma |
| `ukharon_pure` | `--topology ring --plane xdp --detect deadline` | udp, afxdp |
| `ukharon_fp` | `--topology ring --plane send --detect freeze --probe` | any |
| `ukharon_fp_timeout` | `--topology ring --plane send --detect deadline --probe` | any |
| `ukharon_mcast_fp` | `--topology ring --plane mcast --detect deadline --probe` | any |
| `ukharon_passive_fp` | `--topology ring --plane write --detect freeze --probe` | rdma |
| `ukharon_pull_fp` | `--topology ring --plane read --detect read-twice --probe` | rdma |
| `ukharon_pure_fp` | `--topology ring --plane xdp --detect freeze --probe` | udp, afxdp |
| `ukharon_tpure_fp` | `--topology ring --plane xdp-timer --detect kernel-timer --probe` | udp, afxdp |
| `fide_fp_timeout` | `--topology all --plane send --detect deadline --probe` | any |
| `fide_mcast_fp` | `--topology all --plane mcast --detect deadline --probe` | any |
| `fide_passive_fp` | `--topology all --plane write --detect freeze --probe` | rdma |
| `fide_pull_fp` | `--topology all --plane read --detect read-twice --probe` | rdma |
| `fide_pure_fp` | `--topology all --plane xdp --hb-send mcast --detect freeze --probe` | udp, afxdp |
| `ukharon_reg` | `--topology ring --plane register --detect read-twice` | any |
| `ukharon_reg_fp` | `--topology ring --plane register --detect read-twice --probe` | any |
| `fide_reg` | `--topology all --plane register --detect read-twice` | any |
| `fide_reg_fp` | `--topology all --plane register --detect read-twice --probe` | any |

On the **register plane** every node creates one word register per node, named `hb<index>`.
The registers take `Plane::AUTO`: the one-sided plane over RDMA with atomics, the message plane elsewhere.
The heartbeat `cron` writes the register of its own node through a one-op batch.
The monitor `cron` reads the register of each monitored peer through a one-op batch.
The same value twice, or a failed read, is the suspicion.
A tick that finds its batch still open skips and counts, because a register holds one batch in flight.
The count is logged at INFO on the first skip and on every hundredth.

Three matrix cells run rows of the table.
`ukharon ring FD` runs the `ukharon` row, and `ukharon_fp, isolation high` runs the `ukharon_fp` row.
`broadcast fan-out, multicast off` runs the `fide_mcast_fp` row on RDMA with `COMMPASS_RDMA_MULTICAST=off`.

## The benchmarks

`abd_ycsb` is the YCSB benchmark of the CAS-ABD register.
Closed-loop clients issue a mix of gets and updates over a set of registers.
The keys are drawn Zipfian with theta 0.99, or uniform.
Workload A is `get_pct=50` and workload B is `get_pct=95`.

| Word | Meaning |
|---|---|
| `<role>` | `member` hosts a replica of every register; `client` only issues operations and is in no quorum |
| `<port>` | the port of this process, so one host can run several client processes with `name=ip:port` peers |
| `<payload>` | the value size in bytes, one of `2`, `16`, `64`, `128`, `256`, `504` |
| `<warmup>` | the operations a client runs before the measured ones |
| `<dump_dir>` | the directory of the latency dump |

Each client writes the kind and latency of every operation to `<dump_dir>/<node>.csv`.
It then prints `DSM-RESULT role=c …`.
The `onesided` mode takes a payload of 2 bytes only.

`abd_classic` runs a load of the same shape on classic install-if-greater ABD, in
[`abd_classic_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_classic_core.h).
It has no library register underneath: the wire protocol and the replica rule are in the example, on raw routines.
The first `<servers>` peers host the replica, and every later peer is a client process.
Each client writes the same dump and prints `DSM-RESULT role=c … mode=classic …`.
Why the classic rule needs its own wire format is on
[Registers → Building algorithms on top](programming-model/registers.md#building-algorithms-on-top).

`adp_ycsb` benchmarks the Active Disk Paxos register of the distributed systems project, in
[`active_disk_paxos_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/active_disk_paxos_core.h).
Each replica slot is the ranked register of the paper: a read rank, a write rank, the tag of the value and the value.
An operation is an rr-read and an rr-write over a majority, both done with compare-and-swap rounds on the message plane.
A client process keeps `<outstanding>` operations in flight, each on a register of its own, so `<registers>` must be
at least `<outstanding>`.

| Word | Meaning |
|---|---|
| `<ranked\|fast>` | `ranked` is the paper's read, an rr-read and a write-back; `fast` first surveys a majority in one round |
| `<outstanding>` | the operations this client keeps in flight, 1 to 64 |
| `<payload>` | the value size in bytes, one of `8`, `16`, `64`, `256`, `488` |

The other words are those of `abd_ycsb`.
The warm-up lasts `<warmup>` completions and at least 3 s.
Each client writes the same dump and prints `ADP-RESULT role=c …`, then keeps its load on until it is killed.
The play is `ansible/commpass/adp_ycsb.yaml` (`just adp-ycsb`), and the campaign of the project is
`analysis/adp/campaign.py`.

`dp_ycsb` benchmarks the Disk Paxos register of the project's bonus, in
[`disk_paxos_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/disk_paxos_core.h).
A key is one register per client process: each client's block, with a replica slot on every member, the disks.
An operation is a ballot of two phases.
Each phase writes the block of the client to the disks with plain writes on the message plane.
It then reads the blocks of the other clients from the disks that acknowledged, with plain reads.
The clients are the peers whose name starts with `c`, sorted by name, and a client's position among them names its
block.
A client-role process outside the `c` names, or a member among them, exits with an error.
The words are those of `adp_ycsb` without `<ranked\|fast>`, with `<keys>` for `<registers>`.
`<outstanding>` times the other clients must stay within 64, the engine's batches.
Each client writes the same dump and prints `DP-RESULT role=c …`, then keeps its load on until it is killed.
`analysis/dp/compare.sh` runs it against `adp_ycsb` on the loopback.

## The paper's frozen copies

The copies the lines-of-code table of the paper was counted on are in
[`analysis/loc/programs/`](https://github.com/swystems/commpass/tree/main/analysis/loc/programs).
They are not examples and are not built.
Their README names the tag they build at.
See [the lines-of-code count](https://github.com/swystems/commpass/blob/main/analysis/loc/README.md).

## Cross-references

- Method signatures: [API Reference](api.md).
- The model behind the calls: [Programming model](programming-model/index.md).
- The path of a frame from `send` to a peer's routine:
  [Internals → The path of a message](internals/message-path.md).
- The record lines and who reads them: [Reference → Records](reference/records.md).
- Backend selection with `Commpass::Options::backend`:
  [Backends → Override](programming-model/backends.md#override).
