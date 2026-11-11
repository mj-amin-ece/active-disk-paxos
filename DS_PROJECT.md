# Distributed systems 26/27 group project

## Overview

This repository contains the `commpass` C++ library, a fast communication framework for distributed algorithms aggregating OS
bypass, scheduling backends, and system configurations. `commpass` strives to simplify the development of distributed
coordination protocols at the center of high performance datacenter services such as distributed databases, key value
stores, etc.

Your final goal is to implement the following distributed protocol with `commpass` and benchmark on real datacenter
hardware using the cloudlab platform:

- group D: [Disk Paxos](https://link.springer.com/article/10.1007/s00446-002-0070-8)
- group L: [Active Disk Paxos](https://dl.acm.org/doi/10.1145/571825.571837)

These are atomic register protocols that support consistent READ and WRITE operations over a number of nodes which can fail.
Both papers are in the repository, under [`algos/disk-paxos/`](algos/disk-paxos/).

As a [*bonus*], you can implement and test the protocol of the other group _after_ finishing the one assigned to you. Correct
implementation, exhaustive benchmarks, analysis and report of your assigned protocol ensures full grade. Completion of
bonuses will result in extra grade points on top of the full project grade, e.g. 38% instead of 30%. Please mind items labelled with [*bonus*] below.

**NOTE**: try to complete simple tasks first rather than doing everything at once. A good understanding and implementation with a simple benchmark is better than lots of benchmarks and code which are not complete.

## Deliverables

**The following deliverables must be provided in your github fork by the project deadline**

- Implementation of the assigned protocol using commpass' [shared memory API](docs/internal/programming-model/registers.md).
- Benchmarking framework / files / scripts used to run the experiments
- PDF report showing
  - Brief overview of the project objectives and assigned protocol
  - Detailed experimental setup (type of hardware, number of nodes, experiment parameters etc)
  - benchmark results and scientific analysis. For example: why does a particular backend run faster than another?
    Why does a setup result in higher latency?

## Benchmarks

> Note: you only need to benchmark the failure free operation, that is the performance of the protocol without injecting failures

Show the latency against throughput plot for each configuration below.
One curve is one configuration. One point of a curve is one offered load.
The x axis is the throughput the system sustained, in operations per second.
The y axis is the latency a client observed, as the median and as the 99th percentile.

Measure it in a closed loop. A client keeps `N` operations outstanding and issues the next one when one completes.
Sweep `N` from 1 upwards, and add client nodes when one client saturates.
The point at `N = 1` is the unloaded latency. The highest throughput along the sweep is the peak throughput.
Past the knee of the curve the throughput stops growing and the latency rises.

Two references show this plot and say how it is measured:

- Fabio Fontana, *A Flexible Framework for Fast and Stable Distributed Protocol Processing*, master's thesis, USI
  (the PDF is given to you). Section 6.1.2, "Measuring Throughput and Latency", is the method.
  Figure 6.1 is the plot: median and 99th-percentile latency against achieved throughput, there for three, five and
  seven replicas.
  Section 6.4, "Atomic Registers", measures registers: latency against the replica count (Figure 6.17) and
  latency distributions under read and write mixes (Figure 6.18).
- [Electrode](algos/vr-multipaxos/electrode.pdf) (NSDI '23): its evaluation shows the same plot for another system.

**Benchmarks should should test the following:**  
#### Protocols:
- Your implementation with commpass
- [*bonus*]: another implementation of the protocol for comparison (e.g., a research artifact, an online repository, an application which uses Disk/Active Disk Paxos)

#### Backends:
- RDMA. On the xl170 it runs as RoCE on the experiment's Ethernet LAN.
  On the r320 it also runs on native InfiniBand, which only that hardware has (see "RDMA on the r320" below).
- AF_XDP
- UDP

The backend is one word of your program's command line: the same binary runs on the three.

#### Hardware:
- CloudLab's xl170
- CloudLab's r320

#### Number of nodes:
- 1 (the baseline: no fault tolerance)
- 3
- 5

These are the nodes that hold the protocol's state. Each of your experiments has seven nodes.
The remaining nodes run the clients that generate the load: six, four and two of them.

#### Workloads:
- Only READ operations
- Only WRITE operations (random values)
- 50% READ and 50% WRITE operations

## What we suggest to do

The following workstreams can be parallelized if convenient for the group, otherwise we suggest going in order:

#### Protocol and implementation work
- Read commpass docs (see [README.md](README.md) on how to generate the docs website) and understand the general API, architecture, and project goal
- Read the paper and understand the assigned protocol in-depth
- Look at the pseudocode in the paper and at the thesis's Appendix A, which lists the repository's protocols in the
  vocabulary of the library. Section A.3 is the closest to your work: the three register primitives and an algorithm
  on top of them. The appendix was written before the current version of the code. Where the two differ, the code is right.
- Write your protocol's pseudocode in the same form
- Implement the assigned protocol with commpass

#### Benchmarking
- Familiarize with the cloud environment: follow "From a laptop to a running cluster" below, once, end to end
- Run existing `examples/` on cloudlab (step 7 below)
- Set up the benchmark configurations and objectives. The repository's own register benchmark is the model to read:
  the program [`examples/abd_ycsb.cpp`](examples/abd_ycsb.cpp), its play
  [`ansible/commpass/abd_ycsb.yaml`](ansible/commpass/abd_ycsb.yaml), the record line it prints
  ([records](docs/internal/reference/records.md)) and the result file a run writes
  ([results](docs/internal/reference/results.md))
- Benchmark with the different configurations

#### Plots, Report, presentation
- Generate high quality plots which compare the configurations
- Read sources and related work for report's introduction and state of the art analysis
- Write report with scientific description of the experiments and in-depth analysis of the results

## The API you will build on

The documentation covers more than this project uses. Read these pages:

- Getting started: [Quick start](docs/internal/getting-started/quick-start.md),
  [Two processes on one host](docs/internal/getting-started/two-processes.md) and
  [Troubleshooting](docs/internal/getting-started/troubleshooting.md).
- Programming model: [Lifecycle](docs/internal/programming-model/lifecycle.md),
  [Backends](docs/internal/programming-model/backends.md),
  [Registers](docs/internal/programming-model/registers.md) and
  [Timers](docs/internal/programming-model/timers.md).
- [Examples](docs/internal/examples.md), and the reference pages [Records](docs/internal/reference/records.md) and
  [Result files](docs/internal/reference/results.md) when you benchmark.

Skip these. They are about routines that run in the kernel and the hardware offload, which this project does not use:

- [Kernel-side routines](docs/internal/programming-model/kernel-actions.md),
  [Shared state](docs/internal/programming-model/state.md) and the
  [Condition / Update DSL](docs/internal/programming-model/dsl.md).
- The pages on XDP and on adding a backend, under Internals.
- [System configuration](docs/internal/programming-model/system-configuration.md): the defaults are what you need.

[Communication primitives and routines](docs/internal/programming-model/communication.md) is background.
Your protocol reaches the other nodes through registers, not through messages of its own.

The registers, in short:

- A register is one slot of bytes on each replica. The library gives no consistency across the replicas: that is your protocol's job.
- Three operations act on the slot of one replica you name: `read`, `write` and `cas` (compare-and-swap).
- A batch sends one operation to each replica you choose and waits for the number of answers you ask for.
- A node is a `MEMBER`, which holds slots and serves them, or a `CLIENT`, which only issues operations.
- A register lives on one of two planes. The message plane works on every backend.
  The one-sided plane is RDMA only: the replica's NIC serves an 8-byte word and its CPU does nothing.
- The limits: a value of at most 1024 bytes, 512 for a register you `cas` on the message plane, at most 64 nodes.

The repository holds another algorithm written on the same API, an atomic register (ABD), in three forms.
Read them for how a quorum round is written, not for what your protocol does:

- [`examples/protocols/abd_message_core.h`](examples/protocols/abd_message_core.h) with its program
  [`examples/abd_message.cpp`](examples/abd_message.cpp): the message plane alone. Start here.
- [`examples/clean/c_abd.h`](examples/clean/c_abd.h): both planes in one short file.
- [`examples/protocols/abd_core.h`](examples/protocols/abd_core.h): the full version the benchmarks run.

## From a laptop to a running cluster

Every command below is run from the root of your fork. The detail behind each step is in
[CloudLab deployment](docs/internal/getting-started/cloudlab.md), [`cloudlab/README.md`](cloudlab/README.md)
and [`ansible/README.md`](ansible/README.md). CloudLab's own manual is at <https://docs.cloudlab.us>.

### 0. Build and run on your machine first

A cluster is slow to set up and yours for a few hours. Find your bugs on your machine.

On Ubuntu 24.04:

```sh
sudo apt install g++-13 cmake ninja-build pkg-config clang gcc-multilib mold \
                 libfmt-dev libbpf-dev libxdp-dev libibverbs-dev libcgroup-dev liburing-dev
cmake --preset debug
cmake --build --preset debug
ctest --preset debug -L unit
```

Then run the register benchmark as four processes on your machine: three members and one client, over UDP on the
loopback interface. No root is needed. Start each line in its own terminal:

```sh
PEERS="m1=127.0.0.1:14501 m2=127.0.0.1:14502 m3=127.0.0.1:14503 c1=127.0.0.1:14504"
./build/debug/examples/abd_ycsb lo udp message member 14501 50 8 uniform 0 2000 200 64 /tmp/abd $PEERS
./build/debug/examples/abd_ycsb lo udp message member 14502 50 8 uniform 0 2000 200 64 /tmp/abd $PEERS
./build/debug/examples/abd_ycsb lo udp message member 14503 50 8 uniform 0 2000 200 64 /tmp/abd $PEERS
./build/debug/examples/abd_ycsb lo udp message client 14504 50 8 uniform 0 2000 200 64 /tmp/abd $PEERS
```

`PEERS` must reach the program as four words. In `zsh` write `${=PEERS}`.
The client prints one line and the members keep serving until you stop them with Ctrl-C:

```
DSM-RESULT role=c node=c1 backend=udp mode=message member_role=client port=14504 workload=50 ... thr_ops_s=16001 p50_us=55.14 p99_us=115.77 ...
```

Running the program without arguments prints what each word means.
[Two processes on one host](docs/internal/getting-started/two-processes.md) explains the peer list.
[Troubleshooting](docs/internal/getting-started/troubleshooting.md) lists the errors of a first run.

Your own program is one file, `examples/<name>.cpp`. The build picks up every `.cpp` there:
run `cmake --preset debug` again after you add the file, and the binary is `build/debug/examples/<name>`.

For what the loopback cannot do (AF_XDP, RDMA, several hosts) without a cluster, the repository has a
four-node virtual cluster: [Test VM](docs/internal/getting-started/test-vm.md).

### 1. An account and a key

1. Request an account at <https://www.cloudlab.us> and ask to join the project `commpass-26`.
2. Add your SSH public key to the account, on the portal's page for SSH keys.
   Every command below reaches the nodes with that key and no password.

Do both before the instructors create your experiments: a node knows the accounts its project had when it was created.

### 2. The tooling on your machine

The cluster is driven from your machine with `just` recipes that run Ansible.

```sh
sudo apt install just rsync
curl -LsSf https://astral.sh/uv/install.sh | sh   # uv, which manages the Python tooling
just setup                                         # once: creates cloudlab/.venv
export COMMPASS_CLOUDLAB_USER=<your CloudLab user name>
```

Put the `export` in your shell's profile. `just --list` prints every recipe.

### 3. Your experiments

The instructors create the experiments, two per group. Each has seven nodes.
A preset in the repository describes each one, and its name is the word every recipe takes:

| Group | Experiment | Preset | Hardware |
|---|---|---|---|
| D | `groupD-xl170` | `groupd-xl170` | xl170 (Utah): ConnectX-4 Lx, 25 GbE |
| D | `groupD-r320` | `groupd-r320` | r320 (Apt): ConnectX-3, an InfiniBand port and an Ethernet port |
| L | `groupL-xl170` | `groupl-xl170` | xl170 (Utah) |
| L | `groupL-r320` | `groupl-r320` | r320 (Apt) |

A preset's name is all lowercase, also where the experiment's name has a capital letter.
The examples below use `groupd-xl170`. Write your own preset's name in its place.

An experiment expires. Its page on the portal shows when. Tell the instructors before it does.

### 4. The manifest

An experiment's manifest is an XML file that lists its nodes. The instructors send you one per experiment.
Create the directory, then save each manifest under exactly this name:

```sh
mkdir -p cloudlab/manifests
```

| Group | Experiment | File to create |
|---|---|---|
| D | `groupD-xl170` | `cloudlab/manifests/groupd-xl170.manifest.xml` |
| D | `groupD-r320` | `cloudlab/manifests/groupd-r320.manifest.xml` |
| L | `groupL-xl170` | `cloudlab/manifests/groupl-xl170.manifest.xml` |
| L | `groupL-r320` | `cloudlab/manifests/groupl-r320.manifest.xml` |

A file under another name is not found: the recipes build the path from the preset's name.

### 5. The inventory

```sh
just inventory groupd-xl170      # writes ansible/inventories/groupd-xl170.yaml
just inventory groupd-r320       # writes ansible/inventories/groupd-r320.yaml
```

Group L runs the same two commands with `groupl-xl170` and `groupl-r320`.

The inventory is written with the login in `COMMPASS_CLOUDLAB_USER`.
The command warns when the manifest does not list that login: the manifest was made before you joined the project.
The manifest and the inventory belong to one experiment. When an experiment is created again, you need both again.
Git ignores them, because they hold your login and the nodes' names.

### 6. Bootstrap

```sh
just bootstrap groupd-xl170
```

It runs five steps in order. Each is a recipe of its own, to run again alone:

| Step | What it does |
|---|---|
| `just preflight <preset>` | Checks that every node has link on the experiment's LAN and answers a ping. |
| `just prepare <preset>` | Installs the toolchain and the libraries on every node. On the xl170 it installs a newer kernel and reboots. |
| `just deploy <preset>` | Copies your local tree to `/local/commpass` on every node with rsync. |
| `just build <preset>` | Configures and builds the `release` preset on every node. |
| `just discover <preset>` | Runs `examples/discover` on every node at once: the nodes must find each other. |

The first bootstrap of an experiment takes tens of minutes. After a change of your code, only two steps run again:

```sh
just iterate groupd-xl170        # deploy, then build: seconds to a few minutes
```

### 7. Minimal runs

```sh
just discover groupd-xl170                       # every node finds the others
just pingpong groupd-xl170 10000                 # two nodes, 10000 round trips, the backend chosen by the library
just dsm groupd-xl170 udp message 1 1 2000       # registers: backend, plane, writers, readers, operations each
just dsm groupd-xl170 rdma message 1 1 2000      # the same over RDMA
just dsm groupd-xl170 afxdp message 1 1 2000     # the same over AF_XDP
```

`just dsm` runs [`examples/abd.cpp`](examples/abd.cpp) on every node and asserts one `DSM-RESULT` line per active node.
A recipe's parameters are positional. `just --show dsm` prints them with their defaults.
The YCSB-style run with separate member and client processes is `just abd-ycsb`
([Registers, the benchmark](docs/internal/programming-model/registers.md#benchmark)).

#### RDMA on the r320

An r320 has a two-port card: one port is InfiniBand, the other is the Ethernet of the experiment's LAN.
By default RDMA runs as RoCE on the Ethernet port. To run on native InfiniBand:

```sh
just rdma groupd-r320                                  # brings IP over InfiniBand up and runs discover on it
just dsm groupd-r320 rdma message 1 1 2000 true        # the sixth word, ipoib: the run uses the InfiniBand port
```

### 8. Your own program on the cluster

After `just iterate <preset>` your binary is on every node at `/local/commpass/build/release/examples/<name>`.

To try it by hand, open a shell on each node and start it there.
The inventory file names each node's host as `ansible_host`: `ssh <your login>@<that host>`.
The nodes' addresses on the experiment's LAN are the `cluster_ip` values of the inventory file.
One command across the cluster:

```sh
cd ansible
ANSIBLE_INVENTORY=inventories/groupd-xl170.yaml uv --project ../cloudlab run \
    ansible all -m shell -a 'ls /local/commpass/build/release/examples | head'
```

For your benchmark, write a play. Copy [`ansible/commpass/dsm.yaml`](ansible/commpass/dsm.yaml):
it starts a program on every node, waits for the result lines, stops the programs and writes one result file.
The role that does this is documented in [`ansible/roles/commpass_run/README.md`](ansible/roles/commpass_run/README.md).
Save your play beside it, as `ansible/commpass/<your-play>.yaml`, and run it with:

```sh
just _play groupd-xl170 <your-play>.yaml "-e backend=udp"
```

### 9. Results

Make your program print one line per run, in the form the examples use: a prefix, then `key=value` words.
A play that runs through the `commpass_run` role then writes a result file with those lines, the commit,
the nodes' state and the run's variables. The register benchmark does it when its seventh word names a file:

```sh
just dsm groupd-xl170 udp message 1 1 2000 false "$PWD/results/dsm-udp.json"
```

Summarize a result file, or turn it into CSV for your plots:

```sh
cd cloudlab
uv run commpass-cloudlab results summarize ../results/dsm-udp.json
uv run commpass-cloudlab results summarize ../results/dsm-udp.json --csv
```

[Result files](docs/internal/reference/results.md) describes the format.

### When something fails

- A recipe prints the failing task and the node. Run the step again: `deploy` and `build` continue where they stopped.
- `just preflight <preset>` tells a dead link or an unreachable node from a problem of your code.
- A program that ends with `fatal: <code>: <message>` names a code of the
  [exception map](docs/internal/internals/exceptions.md), which says what to do.
- A run left processes behind on the nodes if you interrupted it. Stop them before the next run:

  ```sh
  cd ansible
  ANSIBLE_INVENTORY=inventories/groupd-xl170.yaml uv --project ../cloudlab run \
      ansible all -b -m shell -a "pkill -f '[/]examples/' || true"
  ```
