# Active Disk Paxos on commpass

A linearizable read/write register built with **Active Disk Paxos** (Chockler and Malkhi, 2005) on **commpass**, a
C++23 framework for distributed protocols over UDP, AF_XDP and RDMA. We measured it on two seven-node CloudLab
clusters, over all three backends. This is the project of group L in Distributed Systems 26/27 at the Università della
Svizzera italiana (USI).

**Team:** Mohammad Javad Amin, Leandro De La Cruz, Pedro Galveias, Andrea Gatta and Leonardo Vurchio.
**Supervisor:** Davide Rovelli. **Course teacher:** Prof. Patrick Eugster.

## The idea

Active Disk Paxos assumes active disks: storage that runs a small read-modify-write procedure atomically. commpass has
no such disk. A replica only reads, writes or compare-and-swaps (CAS) the bytes of a slot. We emulate each procedure of
the disk with CAS rounds and keep all of the protocol's logic on the client.

```mermaid
flowchart LR
  A["AtomicRegister<br/>read() and write()"] --> B["Operation<br/>ranked register: CAS rounds<br/>to every replica, a majority answers"]
  B --> C["Slot<br/>one active disk,<br/>emulated by compare-and-swap"]
  C --> D["commpass registers<br/>read, write, cas"]
  D --> E["UDP"]
  D --> F["AF_XDP"]
  D --> G["RDMA"]
```

Without contention an operation takes two quorum rounds: a ranked read, then a ranked write. Our fast read ends in one
round when a majority agrees. Randomized backoff replaces the leader oracle of the paper, and a tag and a value replace
its unbounded history of operations.

## Results

The 5-page report and the final presentation use a campaign of December on the xl170 cluster, mostly with three
runs per point.
With three replicas, the 50/50 mix and 1024 keys:

- An idle operation takes 12 µs over RDMA, 42 µs over AF_XDP and 43 µs over UDP.
- With four client nodes the peaks are 575 kops/s on RDMA, 479 on AF_XDP and 89 on UDP.
- The fast read gives 2.9 to 3.3 times the throughput of the ranked read when every operation is a read.
- A proposed fix to the event loop of commpass raised throughput 2 to 16 times. A timer scan took up to 67 % of the
  cycles of a client.
- With one of three replicas lost the register keeps going; with two lost the client stops with an error.

Adding replicas adds fault tolerance, not throughput. The protocol core has 20 tests, with a linearizability checker
over 450 random adversarial schedules, and they catch each of the 19 bugs we injected.

The extended report covers the earlier campaign of November: 630 points on both clusters, one run each, with RDMA over
InfiniBand on the r320 as a fourth series. Its data is in `results/adp/`. It also states an open question: the Z-shaped
curves of UDP.

## What is in this repository

| What | Where |
|---|---|
| The protocol core | `examples/protocols/active_disk_paxos_core.h` |
| Its tests | `examples/protocols/tests/active_disk_paxos_test.cpp` |
| The benchmark program: a closed loop with N operations in flight | `examples/adp_ycsb.cpp` |
| One load point on CloudLab, and the whole campaign | `ansible/commpass/adp_ycsb.yaml`, `analysis/adp/` |
| The measured data of the November campaign | `results/adp/` |
| The 5-page report | `report/short/adp_report.pdf` |
| The extended report | `report/adp_report.pdf` |
| The final presentation | `report/slides/ADP_commpass_presentation.pdf` |
| The bonus: Disk Paxos on the same register API | `examples/protocols/disk_paxos_core.h`, `analysis/dp/` |
| The commpass framework | `include/`, `src/`, `docs/internal/` |

## Build and test

commpass builds on Linux with g++ 13. The prerequisites are in
[`docs/internal/getting-started/`](docs/internal/getting-started/index.md).

```sh
./build_debug.sh                    # configure and build the debug preset (./build_release.sh for -O3)
ctest --preset debug                # every test; the privileged ones skip without root
ctest --preset debug -L protocols   # the protocol cores, Active Disk Paxos and Disk Paxos among them
```

The benchmark also runs on one Linux machine, every process over UDP on the loopback:

```sh
./build_release.sh
python3 analysis/adp/local.py build/release/examples/adp_ycsb /tmp/adp-one --servers 3 --points 1x1 2x64
python3 analysis/adp/campaign.py table /tmp/adp-one
```

## Run it on CloudLab

[`analysis/adp/README.md`](analysis/adp/README.md) describes the play, the campaign over the whole grid and the guard
that survives node resets. [`DS_PROJECT.md`](DS_PROJECT.md) is the assignment, with the way from a laptop to a running
cluster.

## The commpass framework

This repository is a copy of commpass with our project added. A protocol registers its routines, timers and registers on
one class, `commpass::Commpass`, and the library chooses the backend for the cluster. Its developer documentation is a
MkDocs site under `docs/internal/`:

```sh
pip install -r docs/internal/requirements.txt
mkdocs serve             # http://127.0.0.1:8000/
```

- [`docs/internal/index.md`](docs/internal/index.md): the overview and where to start.
- [`docs/internal/api.md`](docs/internal/api.md): the reference of the `Commpass` class.
- [`docs/internal/examples.md`](docs/internal/examples.md): every example with its command line.
- [`AGENTS.md`](AGENTS.md): the operating guide for coding agents, with the map from each topic to its page.

## Acknowledgments

We thank Davide Rovelli for the supervision of the project, and Fabio Fontana, who wrote commpass.
