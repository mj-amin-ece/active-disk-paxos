# Reference algorithms

!!! info "Source of truth"
    [`algos/`](https://github.com/swystems/commpass/tree/main/algos): the
    pseudocode and the papers, read-only. The examples each algorithm maps to:
    `examples/fd.cpp`, `examples/vr.cpp`, `examples/protocols/` and
    `examples/clean/`.

`algos/` holds the algorithms the examples implement: pseudocode and the
papers behind it. The files are research artefacts and read-only. This page
lists every one and says where its algorithm lives in the examples.

The three `.pseudo` files are old design sketches. They were written before
the API settled, and their `commpass.*` calls are not functions of the
library. Each says so at its top. Read the programs under `examples/` for
what the code does.

| Directory | Files | Algorithm | In the examples |
|---|---|---|---|
| `algos/fd/` | `algos/fd/ukharon_kernel_fd.pseudo`, `algos/fd/ukharon.pdf` | Failure detection on a ring (Ukharon) | `examples/fd.cpp` with `--topology ring`, `examples/clean/c_ufd_two_sided.cpp`, `examples/clean/c_ufd_onesided_read.cpp` |
| `algos/fide/` | `algos/fide/fide.pdf` | Failure detection all-to-all (FiDe) | `examples/fd.cpp` with `--topology all`, `examples/clean/c_fide_multicast.cpp`, `examples/clean/c_fide_onesided_write.cpp` |
| `algos/vr-multipaxos/` | `algos/vr-multipaxos/vr_failfree.pseudo`, `algos/vr-multipaxos/vr_failfree_pure.pseudo`, `algos/vr-multipaxos/vr-revisited.pdf`, `algos/vr-multipaxos/electrode.pdf` | Crash-fault-tolerant replication (VR / Multi-Paxos) | `examples/vr.cpp`, `examples/clean/c_vr.cpp` |
| `algos/dsm/` | `algos/dsm/swarm.pdf` | Shared-memory registers (ABD, CAS-ABD) | `examples/abd.cpp`, `examples/abd_ycsb.cpp`, `examples/clean/c_abd.cpp` |
| `algos/disk-paxos/` | `algos/disk-paxos/disk-paxos.pdf`, `algos/disk-paxos/active-disk-paxos.pdf` | Consensus over shared registers (Disk Paxos) | none: reference reading |

## Failure detector (Ukharon)

- **Pseudocode (an old sketch):** [`algos/fd/ukharon_kernel_fd.pseudo`](https://github.com/swystems/commpass/blob/main/algos/fd/ukharon_kernel_fd.pseudo)
- **Reference:** [`algos/fd/ukharon.pdf`](https://github.com/swystems/commpass/blob/main/algos/fd/ukharon.pdf)
  (USENIX ATC'22; page 105 of the proceedings, "Kernel failures").
- **In the examples:** `fd --topology ring …` ([`examples/fd.cpp`](https://github.com/swystems/commpass/blob/main/examples/fd.cpp)),
  with the shared rules in `examples/protocols/fd_core.h`. The paper's short
  programs are `examples/clean/c_ufd_two_sided.cpp` and
  `examples/clean/c_ufd_onesided_read.cpp`.

### Sketch

Nodes are arranged in a logical ring. Each node sends heartbeats to its
successor and keeps a counter for its predecessor. A periodic check compares
that counter with its value at the previous check. When it has not advanced,
the node declares its predecessor failed and broadcasts a `FAILURE` message.

The Ukharon implementation uses kernel hooks and RDMA reads. A node writes its
heartbeat into a local counter and sends nothing. The node that monitors it
reads the counter with an RDMA read at a fixed interval. Reading the same
value twice is the failure signal.

### Mapping to commpass primitives

| Step in the pseudocode | commpass primitive |
|---|---|
| `cron(freq: 10, callback: hb)` | [`Commpass::cron`](../api.md#cron). `fd` gives it [`Policy::HIGH_THROUGHPUT`](../programming-model/timers.md#policy) for a probe or a heartbeat under 1 ms, `Policy::AUTO` otherwise. |
| `cron(freq: 20, callback: hb_check)` | A second `cron`. |
| `recv_passive(HEARTBEAT, buf: predecessor_hb)` | The [remote memory](../programming-model/backends.md#communication-primitives) of RDMA. The predecessor calls `RemoteMemory::write` into a landing slot of this node, which reads it through `RemoteMemory::buffer`. |
| `recv(FAILURE, callback: on_failure)` | [`Commpass::receive`](../api.md#receive). |

The `opts:` words of the pseudocode (`ACTIVE`, `NO_COPY`, `BROADCAST`,
`LOW_LAT`) are not options of the API. Some exist as separate calls:
`Backend::send` against `RemoteMemory::write`, `Backend::broadcast`, and the
`async::Policy` of a timer. The rest is on the
[roadmap](support-matrix.md#roadmap).

## Failure detector (FiDe)

- **Reference:** [`algos/fide/fide.pdf`](https://github.com/swystems/commpass/blob/main/algos/fide/fide.pdf)
  (USENIX ATC'25).
- **Pseudocode:** none.
- **In the examples:** the all-to-all configurations of the one detector
  program, [`fd --topology all …`](../examples.md#the-failure-detectors-fd).
  The paper's short programs are `examples/clean/c_fide_multicast.cpp` and
  `examples/clean/c_fide_onesided_write.cpp`.

### Sketch

FiDe replaces the ring with **all-to-all** monitoring: every node heartbeats
to every other node and monitors every other node. A node thus sends to
`n − 1` peers per period, where a ring node sends to one. The rule that
suspects a peer is the one `--detect` names, as on the ring.

The FiDe paper also isolates the processes and the network: dedicated,
uninterrupted detector processes, and a software-defined network with traffic
engineering. `fd` reproduces the process half with
[CPU isolation](../internals/isolation.md) (`FD_ISOLATION=high`). Nothing in
the tree reproduces the network half.

### Mapping to commpass primitives

FiDe uses the primitives the ring detector uses. Only who sends to whom
changes: every peer, where the ring has the successor. Each row is a set of
`fd` flags after `--topology all`.

| Heartbeat plane | commpass primitive | `fd` flags |
|---|---|---|
| Two-sided send and receive | A [`Commpass::cron`](../api.md#cron) heartbeat and a [`receive`](../api.md#receive) per peer. | `--plane send --detect deadline` |
| One transmission to all | [`Backend::multicast`](../programming-model/backends.md#communication-primitives) once per period. | `--plane mcast --detect deadline --probe` |
| One-sided WRITE (push) | [`RemoteMemory::write`](../programming-model/backends.md#communication-primitives) to every peer, read there through `RemoteMemory::buffer`. | `--plane write --detect deadline` |
| One-sided READ (pull) | [`RemoteMemory::read`](../programming-model/backends.md#communication-primitives) of every peer's slot. | `--plane read --detect read-twice --probe` |
| Kernel-side receive | A [`receive_kernel`](../api.md#receive_kernel) per monitored peer: each heartbeat is received and stamped in eBPF. The heartbeat leaves as one multicast. | `--plane xdp --detect freeze --probe --hb-send mcast` |

[Examples → The failure detectors](../examples.md#the-failure-detectors-fd)
has the grammar of the flags and every configuration.

## Viewstamped Replication / Multi-Paxos (no failures)

- **User-space pseudocode (an old sketch):** [`algos/vr-multipaxos/vr_failfree.pseudo`](https://github.com/swystems/commpass/blob/main/algos/vr-multipaxos/vr_failfree.pseudo)
- **Kernel-side pseudocode (an old sketch):** [`algos/vr-multipaxos/vr_failfree_pure.pseudo`](https://github.com/swystems/commpass/blob/main/algos/vr-multipaxos/vr_failfree_pure.pseudo)
- **Reference:** [`algos/vr-multipaxos/vr-revisited.pdf`](https://github.com/swystems/commpass/blob/main/algos/vr-multipaxos/vr-revisited.pdf)
  (Liskov and Cowling, "Viewstamped Replication Revisited", page 4).
- **Compared system:** [`algos/vr-multipaxos/electrode.pdf`](https://github.com/swystems/commpass/blob/main/algos/vr-multipaxos/electrode.pdf)
  (Electrode, NSDI'23: the baseline of the paper's replication study).
- **In the examples:** [`examples/vr.cpp`](https://github.com/swystems/commpass/blob/main/examples/vr.cpp)
  realises `vr_failfree.pseudo` and adds the view change. The paper's short
  program is `examples/clean/c_vr.cpp`. No example runs the kernel-side
  version whole: `examples/quorum_kernel.cpp` and `examples/ack_kernel.cpp`
  show its two routines alone.

### Sketch

The normal case of VR with three replicas. A client sends a request to the
primary. The primary sends `PREPARE` to the replicas, collects a quorum of
`PREPARE_OK`, commits and replies. The pseudocode has no view change, no
recovery and no state transfer, and it assumes no message reordering. Its
header lists these assumptions.

`algos/vr-multipaxos/` has the algorithm twice:

- `vr_failfree.pseudo` is the user-space version: the receives, the quorum,
  the ack and the timeout are routines and timers.
- `vr_failfree_pure.pseudo` moves the `PREPARE_OK` quorum and the `PREPARE`
  ack into XDP. A `cron` in user space drains the `to_commit` queue they fill.

### Mapping to commpass primitives

| Step (primary) | User-space | Kernel-side |
|---|---|---|
| `recv(REQ, …)` | [`Commpass::receive`](../api.md#receive) | The same. |
| Send `PREPARE` to the replicas | `Backend::multicast`, or a `Backend::send` loop. | The same. |
| Collect `PREPARE_OK` from a quorum | [`Commpass::quorum`](../api.md#quorum) | [`Commpass::quorum_kernel`](../api.md#quorum_kernel), whose update pushes the op to `to_commit`. |
| Commit and reply | In the update of the quorum. | A `cron` at the highest frequency that pops `to_commit` in user space. |
| Send `COMMIT` | A [`Commpass::timeout`](../api.md#timeout) on `commit_timeout`, re-armed after every `PREPARE`. | The same. |

| Step (replica) | User-space | Kernel-side |
|---|---|---|
| Answer `PREPARE` with `PREPARE_OK` | [`Commpass::ack`](../api.md#ack) | [`Commpass::ack_kernel`](../api.md#ack_kernel): the condition, the updates, then the reply. |
| Drain `to_commit` | Not needed: the commit runs inside the ack. | A `cron` that pops `to_commit`. |
| Receive `COMMIT` | [`Commpass::receive`](../api.md#receive) | The same. |

`examples/vr.cpp` is the command line. The replica and the client are in
`examples/protocols/vr_replica.h`, and the rules they share in
`examples/protocols/vr_core.h`.

The primary:

- It `receive`s the requests.
- It sends each `PREPARE` as one `multicast` where the backend has a group
  that the members alone receive, and as a send loop elsewhere. `--unicast`
  and `--multicast` force one or the other.
- It tallies the `PREPARE_OK`s through the keyed `quorum`. The round key is
  the view above the op number, and the window is the rounds.
- It commits in order over the quorate ops (`mark_quorate`, `advance_commit`).
- It carries the commit point on every `PREPARE`. Under `--commit-broadcast`
  it also sends a `COMMIT` at every advance.
- It heartbeats a `COMMIT` from a `cron` at a quarter of the view timeout
  when it sent nothing to the backups.

A backup:

- It answers a `PREPARE` of its view through two `ack`s: one for the next op,
  one for a duplicate (`prepare_kind`, `acceptable_view`).
- It holds a `PREPARE` ahead of a gap in a `receive`.
- It takes a `COMMIT` in a `receive` and does not acknowledge it.
- It keeps a `timeout` that the messages of the primary re-arm. The expiry
  starts the view change.

The view change:

- The suspicion is multicast as `START_VIEW_CHANGE` for the next view.
- A keyed `quorum` of f other suspicions, its key the view, sends
  `DO_VIEW_CHANGE` and the uncommitted ops to the next primary.
- A keyed `quorum` of f `DO_VIEW_CHANGE`s at that primary merges the logs by
  the VR rule: the largest last normal view, then the largest op.
- That primary multicasts `START_VIEW`, and every replica installs it.

The client:

- It steps the loop itself (`Commpass::step`) and scans for requests past the
  retransmit timeout between two steps.
- A retransmission rotates over the replicas. The view of a reply names the
  primary.
- A watchdog thread aborts a run that stalls.

### Reading the pseudocode

The calls of the pseudocode are not the calls of the API. The substitutions:

- `commpass.send(opts: …)` is [`Backend::send`](../programming-model/backends.md#communication-primitives). Most of its `opts` are on the roadmap.
- `commpass.recv(opts: NO_COPY, …)` is a `receive` routine the loop runs. `Backend::poll` is underneath, and it copies no frame.
- `commpass.timeout(timeout_obj: x, …)` is `Commpass::timeout`. It returns an `async::TimerHandle` with `reset()` and `stop()`.
- `commpass.recv_passive` of the detector is `RemoteMemory::write` and
  `RemoteMemory::buffer`, on RDMA.
- `commpass.quorum_pure(… condition = (quorum: 1) … update: …)` is [`Commpass::quorum_kernel`](../api.md#quorum_kernel) with a [`meta::Condition`](../programming-model/dsl.md) and a `meta::Updates`.
- `commpass.ack_pure(…)` is [`Commpass::ack_kernel`](../api.md#ack_kernel).

## Shared-memory registers (ABD / CAS-ABD)

- **Compared system:** [`algos/dsm/swarm.pdf`](https://github.com/swystems/commpass/blob/main/algos/dsm/swarm.pdf)
  (SWARM, SOSP'24: the system the paper compares its registers against).
  [CloudLab → DM-ABD baseline](../getting-started/cloudlab.md#dm-abd-baseline-swarm-sosp24) says how to run it.

`algos/` carries no ABD pseudocode. The library ships the raw per-replica
register primitives, which make no consistency promise. Multi-writer
**CAS-ABD** is written on top of them in
[`examples/protocols/abd_core.h`](https://github.com/swystems/commpass/blob/main/examples/protocols/abd_core.h),
which is both the implementation and the reference text.

| File | What it holds |
|---|---|
| `examples/protocols/abd_core.h` | CAS-ABD over either plane. `examples/abd.cpp` and `examples/abd_ycsb.cpp` run it. |
| `examples/protocols/abd_message_core.h` | CAS-ABD on the message plane alone, run by `examples/abd_message.cpp`. |
| `examples/protocols/abd_onesided_core.h` | CAS-ABD on the one-sided plane alone, run by `examples/abd_onesided.cpp`. |
| `examples/protocols/abd_classic_core.h` | Classic multi-writer ABD, the install-if-greater variant, run by `examples/abd_classic.cpp`. |
| `examples/clean/c_abd.h` | The paper's short program, run by `examples/clean/c_abd.cpp`. |

For the protocol and the two planes it runs on, see
[Registers](../programming-model/registers.md#building-algorithms-on-top).

## Consensus over shared registers (Disk Paxos)

- **Reference:** [`algos/disk-paxos/disk-paxos.pdf`](https://github.com/swystems/commpass/blob/main/algos/disk-paxos/disk-paxos.pdf)
  (Gafni and Lamport, *Disk Paxos*, Distributed Computing 2003). Paxos where the
  processes agree through reads and writes of blocks on shared disks, one block
  per process per disk, with no message passing between the processes.
- **Reference:** [`algos/disk-paxos/active-disk-paxos.pdf`](https://github.com/swystems/commpass/blob/main/algos/disk-paxos/active-disk-paxos.pdf)
  (Chockler and Malkhi, *Active Disk Paxos with infinitely many processes*,
  Distributed Computing 2005). The disks are replaced by active objects with a
  read-modify-write primitive, so the number of processes need not be known.

There is no pseudocode. Disk Paxos is implemented as the bonus of the distributed systems project, a read/write
register in `examples/protocols/disk_paxos_core.h`, and Active Disk Paxos as its main part, in
`examples/protocols/active_disk_paxos_core.h`.
Consensus written over the registers of the one-sided plane is the follow-up these
two papers inform. Those registers are the `read_word`, `write_word` and `cas_word` of
[`backends::OneSided`](../programming-model/backends.md#communication-primitives)
on the memory of a passive replica. CAS-ABD above is the register layer such a
protocol would run on.

## See also

- The catalogue of actions: [Programming model](../programming-model/index.md).
- The kernel-side mechanics: [Kernel-side routines](../programming-model/kernel-actions.md), [DSL](../programming-model/dsl.md).
- External papers on RDMA and schedulers: [Further reading](resources.md).
