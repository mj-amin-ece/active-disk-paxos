# Ansible automation for commpass

Configuration management for a commpass cluster: install dependencies,
sync source, build, smoke-test. Drives a CloudLab cluster (via
`cloudlab/profile.py` + presets) or any other Ansible-reachable group
of hosts. Playbooks live under `commpass/`; `electrode/` provisions the
Electrode NSDI'23 baseline (a separate environment, see below).

Patterned on `swystems/det-bypass`'s `ansible/` layout. `commpass/prepare.yaml`
also provisions the Vagrant test cluster (`vm: true`), so there is one
dependency list.

## Prerequisites on your dev box

```sh
sudo apt install ansible just
# The `just` recipes run Ansible from the uv-managed cloudlab/ environment, so they need uv: see ../cloudlab/README.md
```

SSH key auth must be set up to every node (no passwords).

## Recommended interface: `just` from the repo root

The recipes in `../justfile` wrap every common operation:

```sh
just preflight <preset>     # experiment-LAN link + ping-mesh check (fails fast)
just prepare   <preset>     # install deps on every node
just deploy    <preset>     # rsync local commpass tree
just build     <preset>     # cmake configure + build
just discover  <preset>     # examples/discover smoke test
just bootstrap <preset>     # preflight + prepare + deploy + build + discover
just iterate   <preset>     # deploy + build (the typical dev loop)
```

Each `<preset>` matches a CloudLab preset name; the recipes look for
`inventories/<preset>.yaml`. Generate those with
`just inventory <preset>` after downloading the experiment manifest
(see `../cloudlab/README.md`).

## Every recipe

`just --list` prints every recipe with its parameters and their defaults.
`just --show <recipe>` prints one recipe as written. For a recipe that runs a
play, that shows the `-e` word each parameter becomes. In the tables a
parameter in angle brackets is required and one in square brackets has a
default. The parameters are positional, so setting one means giving every
parameter before it.

### The cluster's lifecycle

In this table and the next, a recipe that runs a play takes the preset `vm`
for the Vagrant cluster, as in `just shield vm 2-3`. The VM is provisioned
with `just vm-provision`, not `just prepare vm`: only the Vagrantfile passes
`vm: true` to the play. `extra` holds further words for `ansible-playbook`,
such as `"-e build_preset=debug"` or `"--limit node1"`.

| Recipe | What it does | Detail |
|---|---|---|
| `just inventory <preset>` | Writes `inventories/<preset>.yaml` from the preset and the manifest at `cloudlab/manifests/<preset>.manifest.xml`. | [`cloudlab/README.md`](../cloudlab/README.md#3-download-the-manifest--generate-the-inventory) |
| `just from-manifest <preset>` | Runs `just inventory`, then `just bootstrap`. | [Typical flows](#typical-flows) |
| `just preflight <preset> [extra]` | Runs `commpass/preflight.yaml`: the cluster interface of each node must have carrier and every peer must answer a ping. | [File layout](#file-layout) |
| `just prepare <preset> [extra]` | Runs `commpass/prepare.yaml`, which installs the toolchain and the commpass dependencies on every node. | [File layout](#file-layout) |
| `just deploy <preset> [extra]` | Runs `commpass/deploy.yaml`, which copies the local tree to `base_dir` on every node with rsync. | [File layout](#file-layout) |
| `just build <preset> [extra]` | Runs `commpass/build.yaml`, which configures and builds the CMake preset `build_preset` on every node. | [File layout](#file-layout) |
| `just discover <preset> [extra]` | Runs `commpass/discover.yaml`: `examples/discover` on every node at once, as a smoke test. | [File layout](#file-layout) |
| `just bootstrap <preset>` | Runs preflight, prepare, deploy, build and discover, in that order. | [Typical flows](#typical-flows) |
| `just iterate <preset>` | Runs deploy, then build. | [Iterating on code](#iterating-on-code) |
| `just tune <preset> [state] [extra]` | Runs `commpass/tune.yaml`: `tuned`, the default, applies the NIC and CPU tuning, and `default` or `stock` restores the recorded state. | [File layout](#file-layout) |
| `just shield <preset> [cores] [extra]` | Runs `commpass/shield.yaml`: a core range such as `2-19` is isolated at boot, and `stock`, the default, restores the boot line. | [File layout](#file-layout) |
| `just rdma <preset> [extra]` | Runs `commpass/rdma.yaml`, which brings IPoIB up and runs `examples/discover` over the InfiniBand plane. | [File layout](#file-layout) |

### The benchmark plays

A `results` parameter names the result file the run writes on the controller.
Empty, the default, writes none.

| Recipe | What it does | Detail |
|---|---|---|
| `just pingpong <preset> [iterations] [extra]` | Runs `commpass/pingpong.yaml`: the first host pings and the second echoes for `iterations` round trips, 10000 by default. | [File layout](#file-layout) |
| `just dsm <preset> [backend] [mode] [writers] [readers] [ops] [ipoib] [results] [timeout] [nodes] [extra]` | Runs `commpass/dsm.yaml`: `examples/abd` on the first `nodes` hosts, all by default, of which `writers` write and `readers` read. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just load <preset> [backend] [mode] [op] [target] [clients] [ops] [ipoib] [results] [timeout] [nodes] [extra]` | Runs `commpass/load.yaml`: `clients` hosts run a closed loop of the register primitive `op` against the target `one`, `self` or `spread`. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just abd-ycsb <preset> [binary] [backend] [mode] [get_pct] [registers] [dist] [ops] [warmup] [payload] [servers] [client_procs] [port_base] [ipoib] [results] [results_dir] [timeout] [nodes] [extra]` | Runs `commpass/abd_ycsb.yaml`: a YCSB workload of `abd_ycsb` or `abd_classic`, where `servers` hosts run one member process each and every other host runs `client_procs` client processes. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just adp-ycsb <preset> [backend] [get_pct] [servers] [clients] [outstanding] [reads] [registers] [dist] [ops] [warmup] [payload] [client_procs] [port_base] [ipoib] [results] [results_dir] [timeout] [nodes] [extra]` | Runs `commpass/adp_ycsb.yaml`: one load point of the Active Disk Paxos register of the distributed systems project. `servers` hosts run one member process each, and `clients` of the remaining hosts run client processes that keep `outstanding` operations in flight. `analysis/adp/campaign.py run <preset>` runs the whole grid of the project through it. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just vr <preset> [backend] [requests] [load] [retransmit] [f] [results] [pin] [clients] [flags] [extra]` | Runs `commpass/vr.yaml`: `examples/vr` with `2f+1` replicas and `clients` client nodes, each sending `requests` requests. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just ukharon <preset> [backend] [hb] [check] [duration] [kill_node] [kill_after] [results] [pin] [flags] [isolation] [extra]` | Runs `commpass/ukharon.yaml`: the failure detector `examples/fd` on every host for `duration` seconds, where the node `kill_node` names, none by default, kills itself. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |
| `just ukharon-fp <preset> [backend] [hb_us] [x_us] [run_s] [flags] [isolation] [results] [extra]` | Runs `commpass/ukharon_fp.yaml`: the false-positive probe `examples/fd --probe` on two hosts for `run_s` seconds. | [File layout](#file-layout), [result files](../docs/internal/reference/results.md) |

### The scenario matrix and the milestones

| Recipe | What it does | Detail |
|---|---|---|
| `just matrix <preset> [only]` | Probes every host, runs every matrix cell the cluster supports, or those the regex `only` matches, and writes the tier's matrix file, `.matrix/baselines/<preset>.md` (`COMMPASS_BASELINES` names another directory). | [`cloudlab/README.md`](../cloudlab/README.md#scenario-matrix) |
| `just compare <tier> [ref] [extra]` | Compares the matrix file of the tier, cell by cell, with the one at the git ref `ref` or in the file `ref`. | [`cloudlab/README.md`](../cloudlab/README.md#scenario-matrix) |
| `just milestone <preset> <before> <workspace> [old] [new]` | Runs `analysis/milestone/milestone.sh`: the milestone of one hardware tier against the git ref `before`, with every log under `workspace`. | [`analysis/milestone/README.md`](../analysis/milestone/README.md) |
| `just figures <tier> <figure> <workspace> [state]` | Runs the campaign for one of the paper's figures, where `figure` is `vr`, `fd` or `registers`, with its results under `workspace`. | [`analysis/milestone/figures/README.md`](../analysis/milestone/figures/README.md) |

The `extra` of `just compare` holds options of `commpass-cloudlab compare`:
`--rename`, `--new` and `--force`.

### The Electrode baseline

These recipes run the plays of `electrode/` and need an Electrode cluster.

| Recipe | What it does | Detail |
|---|---|---|
| `just electrode-prepare <preset> [limit]` | Upgrades the nodes to the mainline kernel 5.8.0, reboots into it and installs the build dependencies of Electrode. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-fetch <preset> [limit]` | Clones the Electrode source onto the nodes. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-configure <preset> [f]` | Applies the NIC tuning and generates `config.txt`, `CLUSTER_SIZE` and `eths[]` for `2f+1` replicas. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-build <preset> [f] [opt]` | Builds the eBPF handler, the replica and the client with the optimization flags `opt`, all three by default. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-bootstrap <preset> [f]` | Runs prepare, fetch, configure and build, in that order. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-run <preset> [f] [n] [threads] [accelerated] [results] [clients]` | Runs one experiment: it starts the handler and the replicas, runs the client for `n` requests, prints its result and tears down. | [Electrode baseline](#electrode-nsdi23-baseline) |
| `just electrode-stop <preset>` | Stops a running or crashed experiment and detaches its XDP and TC programs from the NIC. | [Electrode baseline](#electrode-nsdi23-baseline) |

### The test VM

| Recipe | What it does | Detail |
|---|---|---|
| `just vm-up [nodes]` | Runs `vagrant up` in `vm/` for the named nodes, all four by default. | [`test-vm.md`](../docs/internal/getting-started/test-vm.md#driving-the-vm-with-the-playbooks) |
| `just vm-provision` | Runs `vagrant provision`, which runs the provisioning play again on the running nodes. | [`test-vm.md`](../docs/internal/getting-started/test-vm.md#driving-the-vm-with-the-playbooks) |
| `just vm-play <playbook> [extra]` | Runs one play of `commpass/` against the VM, as in `just vm-play discover.yaml`. | [`test-vm.md`](../docs/internal/getting-started/test-vm.md#driving-the-vm-with-the-playbooks) |
| `just vm-build` | Runs `vagrant rsync`, then `commpass/build.yaml` on every node. | [`test-vm.md`](../docs/internal/getting-started/test-vm.md#build-inside-the-vm) |
| `just vm-test [filter]` | Runs `commpass/unit_tests.yaml` under the `debug` preset: `ctest` as root on node1, with `filter` as its `-R` regex. | [`tests.md`](../docs/internal/reference/tests.md) |
| `just vm-matrix [only]` | Probes the nodes, runs every matrix cell the VM supports, or those the regex `only` matches, and writes the tier's matrix file, `.matrix/baselines/vm.md`. | [`cloudlab/README.md`](../cloudlab/README.md#scenario-matrix) |
| `just vm-cells <only>` | Runs the matrix cells the regex `only` matches and writes them to `.matrix/vm/check.md`. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#what-runs-on-a-change) |
| `just vm-check [only]` | Builds on the nodes, runs the tests as root on node1 under `debug` and `asan`, then runs `just vm-cells` when `only` is given. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#what-runs-on-a-change) |
| `just vm-fold-accept <playbook> <reference> <candidate> [extra]` | Runs one play twice on the VM, once per program, and compares the record shapes of the two result files. | [`test-vm.md`](../docs/internal/getting-started/test-vm.md#driving-the-vm-with-the-playbooks) |

### The developer's and the tooling's own

| Recipe | What it does | Detail |
|---|---|---|
| `just check` | Builds the `debug`, `asan` and `release` presets, runs `ctest` under `debug` and `asan`, then the docs build, the hooks, the tooling tests, the checks and `just tidy`. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#what-runs-on-a-change) |
| `just check-ubuntu [commit]` | Runs every line of `just check` on a commit (HEAD by default) in a container of the workflow's environment, Ubuntu 24.04 with the workflow's packages. Needs docker. The logs land in `build/ci/`. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#lint-and-format) |
| `just push [args]` | Runs `just check`, then `git push` with the arguments given. The check is not a push hook: the remote closes a connection that waits for it. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#lint-and-format) |
| `just tidy` | Lints every unit of `src/`, `examples/` and `tests/` in parallel, with the clang-tidy the pre-push hook pins. Every enabled check is an error. | [`analysis/readability/README.md`](../analysis/readability/README.md) |
| `just doxygen` | Renders the API reference from the doc blocks of the public headers into `build/doxygen/html`, by the `Doxyfile` at the root. | [`local-docs.md`](../docs/internal/getting-started/local-docs.md#the-api-reference-from-the-headers) |
| `just test` | Runs `ctest --preset debug --output-on-failure`, which needs the `debug` build. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#run-the-tests) |
| `just local-debug` | Configures and builds the `debug` preset on this machine. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#build-scripts) |
| `just local-release` | Configures and builds the `release` preset on this machine. | [`build-and-test.md`](../docs/internal/getting-started/build-and-test.md#build-scripts) |
| `just setup` | Runs `uv sync` in `cloudlab/`, which creates the Python environment of the CloudLab tooling and of Ansible. | [`cloudlab/README.md`](../cloudlab/README.md#one-time-setup) |
| `just typecheck` | Runs `basedpyright` over the CloudLab tooling. | [`cloudlab/README.md`](../cloudlab/README.md#type-checking) |
| `just validate` | Validates every preset under `cloudlab/presets/` and `cloudlab/presets/campaigns/`, offline. | [`cloudlab/README.md`](../cloudlab/README.md#validation) |
| `just validate-one <preset>` | Validates the one preset of that name. | [`cloudlab/README.md`](../cloudlab/README.md#validation) |
| `just validate-remote` | Validates every preset and asks the repository of each whether its branch or tag exists. | [`cloudlab/README.md`](../cloudlab/README.md#validation) |
| `just schema` | Regenerates `cloudlab/preset.schema.json` from the preset model. | [`cloudlab/README.md`](../cloudlab/README.md#validation) |
| `just presets` | Regenerates the presets page, `docs/internal/getting-started/presets.md`. | [`presets.md`](../docs/internal/getting-started/presets.md) |

## File layout

Playbooks are split by project: `commpass/` (commpass itself) and `electrode/`
(the Electrode NSDI'23 baseline, see below). `ansible.cfg` and `inventories/`
are shared at the top level: an inventory is just a host list and is
project-agnostic.

| Path | Purpose |
|---|---|
| `ansible.cfg` | Pipelining + ControlPersist + default inventory pointer (shared). |
| `inventories/<name>.yaml` | One inventory per active experiment, typically generated by `just inventory <preset>` (calls `commpass-cloudlab inventory`). Shared by both projects. |
| `inventories/cloudlab.yaml` | Default inventory template; replace with the active experiment's name, or point `ANSIBLE_INVENTORY` at the right file. |
| `commpass/preflight.yaml` | Per-node experiment-LAN carrier check + full ping mesh. Fails fast with a ticket-ready diagnostic (transceiver EEPROM + kernel log) instead of letting one dead link deadlock discovery cluster-wide. |
| `commpass/prepare.yaml` | Install toolchain + commpass deps (idempotent). `liburing-dev` is among them, for the io_uring example backend. On hardware it also installs the running kernel's `linux-tools`, for the profiles. `vm: true` (the Vagrantfile passes it) keeps the box kernel and adds Soft-RoCE instead of the HWE kernel. |
| `commpass/deploy.yaml` | rsync local commpass tree to every node. `.matrix/` and `.superpowers/` (local scratch) are excluded with `build/`, `external/`, `.git/` and the root's `results/` (the controller's result files, which no node reads). |
| `commpass/build.yaml` | `cmake --preset {{ build_preset }}` on every node. |
| `commpass/bootstrap.yaml` | Clone commpass from a git repo + build. Used by the auto-bootstrap startup script in `cloudlab/profile.py` (and by AE reviewers). The "no local dev box" variant of deploy+build. |
| `commpass/discover.yaml` | Run `examples/discover` concurrently on every node: a smoke test, bounded by max(180 s, 60 s × nodes). |
| `commpass/rdma.yaml` | Bring IPoIB up and run discover over the native InfiniBand plane (CloudLab r320 / ConnectX-3 VPI). That plane is a choice beside the RoCE port the cluster LAN maps to. The subnet of the plane is the experiment's own, `10.<64 + h % 64>.<h' % 256>` from a hash of the inventory's name. `ipoib_plane_subnet` in the inventory's vars overrides it. The fabric is shared with other experiments, so a fixed 10.10.99 collides. `dsm.yaml`, `load.yaml` and `abd_ycsb.yaml` derive the same subnet. |
| `commpass/primitives.yaml` | Run `examples/primitives` on three hosts through the run role. The initiator times every primitive the backend offers and prints `PRIM-RESULT` lines; the play waits for its `PRIM-DONE`. Variables: `backend`, `ops`, `power`. Under the `perf stat` wrapper of the baseline, the stat output is fetched beside the result file (`run_stat_out`). |
| `commpass/pingpong.yaml` | Run `examples/pingpong`, which exercises the actual data path. `backend`, `verify` and `window` map to the program's flags. Prints the programs' stdout and stderr, so a cell's log carries the diagnosis of a run. The stderr holds the library's warnings: a refused wake-up, the AF_XDP socket's statistics. `pin_core` is empty, a core, or `last` (the last core of the host). On a tuned tier the last core is away from the interrupt core, which the window-64 AF_XDP cell needs. |
| `commpass/dsm.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run `examples/{{ binary }}` on the first `node_count` nodes (default all), every node in the background. The binary is `abd` by default and `clean/c_abd` for the `clean program` cells: CAS-ABD over the register primitives. The first `writers` hosts write, the next `readers` read, and the rest are pure replicas. Each active node is waited for on its one `DSM-RESULT` line (`run_wait_for`, bounded by `run_timeout`). Every node in that slice is a replica, so `node_count` is the cluster size and thus the quorum. `use_ipoib=true` puts the run on the IPoIB plane (r320; needs `rdma.yaml` first). `kill_node` (a 1-based index into the run's nodes, or a name; default nobody) and `kill_after_s` (default 3) kill one replica mid-run. The delay is counted from the replica's own `DSM-READY` record line, which is printed at every log level. `abd` sleeps 2 s between its readiness and its load, so the kill lands 1 s into it. The `DSM-PEERS ... unreachable=1` line of the active nodes is then asserted. |
| `commpass/abd_ycsb.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run `examples/abd_ycsb` or `examples/abd_classic` in the SWARM process split. These are SWARM-style YCSB workloads over a small replica set. The split is `servers` member processes, one per server host, and `client_procs` client processes on every remaining host (ports `port_base+k`). The play waits for the `DSM-RESULT` line and the latency dump of every client process. It fetches the dumps and the member logs into `results_dir`. See the play header for the variables. |
| `commpass/adp_ycsb.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run `examples/adp_ycsb`, the Active Disk Paxos register. The first `servers` hosts run one member process each; `clients` of the hosts behind them (0 = all) run `client_procs` client processes each, every one keeping `outstanding` operations in flight. The play waits for the `ADP-RESULT` line and the latency dump of every client process, and fetches the dumps and the member logs into `results_dir`. `pin_core` pins every process to one core (`taskset -c`), which is recorded in the result file. On a tuned tier, core 1 keeps the processes off the interrupt core. See the play header for the variables. |
| `commpass/load.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run `examples/register_load` on the first `node_count` nodes in IP order (default all). It is a saturation study of the raw register primitives: per-replica read/write/cas. The first `clients` hosts run a closed loop of `load_op` against `load_target`, the rest are pure servers; each client prints a `LOAD-RESULT` line. One operation is in flight per client, so `clients` is the offered concurrency. `load_target=one` hammers the highest-IP node, which the play keeps a pure server by slicing the clients off the low end. The primitive-level complement of `dsm.yaml`, whose ABD quorum fan-out spreads its load by construction. |
| `commpass/ukharon.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run the operational failure detector `examples/fd` on the first `node_count` hosts in sorted order (0 = all). `fd_flags` selects the variant; the default is the `ukharon` row of the table in [`docs/internal/examples.md`](../docs/internal/examples.md). The play optionally kills one node mid-run; see the play header for the variables. Asserts every ring node reached `FD-CONFIG` and did not abort. `udp_multicast_group` gives the UDP backend a multicast group to join, as `COMMPASS_UDP_MULTICAST_GROUP` in the program's environment. `fd_power` is `FD_POWER`, the power level, in the program's environment. `fd_cores` is `FD_CORES`, the instance's cores. `fd_queues` is `FD_QUEUES`, the NIC RX queue steered to the process. |
| `commpass/vr.yaml` | Run the VR benchmark (`examples/vr` with `vr_flags`: `--log`, `--execute-replicas`, `--commit-broadcast`) with `2f+1` replicas and `clients` client nodes through the `commpass_run` role; see the play header for the variables. Asserts every client printed its `VR-RESULT` line (a stalled or aborted client fails the play); with `results_file` the role writes the run's result file. `udp_multicast_group` gives the UDP backend a multicast group to join, as `COMMPASS_UDP_MULTICAST_GROUP` in the program's environment. `kill_node` (a 1-based index into the run's hosts, or a name; a replica) and `kill_after_s` SIGKILL that replica `kill_after_s` seconds after its banner line. The play then asserts the view-change line of a surviving replica. It also asserts the client's own `vr: the primary changed` line in every client's log (a load that ended before the kill has none). These are the matrix's `vr f=1, primary killed` cells. |
| `commpass/ukharon_fp.yaml` | Through the `commpass_run` role (with `results_file`, the run's result file): run a false-positive probe, `examples/fd --probe`, on `fp_node_count` hosts for `run_s` seconds. `fd_flags` selects the variant; the default is the `ukharon_fp` row of the same table. The play collects every node's log and asserts each reached its `FD-FP-SUMMARY` (a node that aborted fails the play). `fd_extra_env` passes environment variables to the probe. `udp_multicast_group` gives the UDP backend a multicast group to join, as `COMMPASS_UDP_MULTICAST_GROUP` in the program's environment. `fd_power` is `FD_POWER`, the power level, in the program's environment. `fd_cores` is `FD_CORES`, the instance's cores. `fd_queues` is `FD_QUEUES`, the NIC RX queue steered to the process. |
| `commpass/single.yaml` | One single-node demo on the first host (`example`, `args`, `run_s` as the safety net). The demos exit on their own, so rc must be 0 (124, the `timeout` wrapper, is a failure). `expect` is a regex the stdout must match. |
| `commpass/demo.yaml` | A multi-node demo on the first `node_count` hosts (version-sorted), each running `example <iface> <args> h1=ip h2=ip …`. The role of a program is its position in the list. The rc must be 0 on every host, and `expect` is a regex the stdout of host `expect_host_index` must match. |
| `commpass/atomic.yaml` | Two-node smoke test of the one-sided atomics; `inflight=true` asserts the four-in-flight phase's `ATOMIC-INFLIGHT … ok=1` line (the `atomics, four in flight` cell). |
| `commpass/unit_tests.yaml` | `ctest --preset {{ build_preset }}` as root on the first host, with `COMMPASS_TEST_IFACE` set to the cluster interface (the NIC-bound tests skip without it). `ctest_args` passes extra arguments (`just vm-test "<regex>"`). `build_first=true` configures and builds `build_preset` first (the sanitizer cells). |
| `commpass/capabilities.yaml` | Per-host probe fetched to `caps_dir`: interface, RDMA devices, driver, kernel, RX queue count, tune state, `io_uring` (liburing installed and the kernel allowing it) and the boot-isolated cores (`isolated_cores`). The scenario matrix plans its cells from it and prints the node state in its header. |
| `commpass/tune.yaml` | NIC/CPU tuning A/B switch (`nic_tuning=tuned\|default`; `stock` is `default`, the shield play's word for its restore). It detects the interface bearing `cluster_ip` and includes the `nic_tuning` role. The role records a node's stock state on its first `tuned` run (`/var/lib/commpass/tune-default.json`), restores from that record and refuses `default` without one. Never run by prepare/bootstrap. |
| `commpass/shield.yaml` | The boot shield (`just shield <preset> <cores>\|stock`): `isolcpus=`, `nohz_full=`, `rcu_nocbs=` and `rcu_nocb_poll` for a core range in `/etc/default/grub`. It runs `update-grub` and a reboot only when the boot line changed. It then takes the workqueues' cpumask off the shielded cores and sets `kernel.sched_rt_runtime_us=-1`, the provisioning of the paper's tuned detectors. Those two settings do not survive a reboot. `stock` removes the words and restores both. The state is in `/var/lib/commpass/shield-state`; the capabilities probe reports `/sys/devices/system/cpu/isolated` as the matrix header's `isolated cores`. |
| `roles/commpass_run/` | "Launch, collect, reap, write" for the seven benchmark plays, `primitives.yaml` included. It writes one result file per run against the schema of [`docs/internal/reference/results.md`](../docs/internal/reference/results.md), through `commpass-cloudlab results assemble`, when the play is given `results_file`. The role's README names its variables and entry points. |
| `roles/nic_tuning/` | The NIC/CPU tuning itself (sysctls, MTU 3000, coalescing off, single or spread queues and IRQs, performance governor), recorded and restorable. Included by `commpass/tune.yaml` and `electrode/configure.yaml`, so the two systems are tuned alike. |
| `electrode/*.yaml` | Provision the Electrode NSDI'23 baseline (Ubuntu 20.04 + kernel 5.8). See the Electrode section. |

## Host order

Every play that takes "the first N hosts" slices the inventory in **natural**
order (`community.general.version_sort`: `node2` before `node10`), the same
order the scenario matrix plans with. These are `vr.yaml`, `ukharon.yaml`,
`dsm.yaml`, `abd_ycsb.yaml`, `ukharon_fp.yaml` and `demo.yaml`. `load.yaml`
sorts by IP instead, for the reason its header gives, and `primitives.yaml`
takes the inventory's first three as listed, unsorted. `single.yaml`,
`atomic.yaml` and `unit_tests.yaml` take the first host or two from a plain
sort of the names.

## Multi-cluster workflow

Each CloudLab experiment gets its own inventory file under
`inventories/`, generated from the manifest. To switch between clusters,
pass `ANSIBLE_INVENTORY`:

```sh
# Working against the basic 3-node smoke-test cluster:
ANSIBLE_INVENTORY=inventories/basic-apt-r320-3.yaml \
    ansible-playbook commpass/prepare.yaml commpass/deploy.yaml commpass/build.yaml

# Switching to the perf cluster for evaluation runs:
ANSIBLE_INVENTORY=inventories/perf-utah-xl170-5.yaml \
    ansible-playbook commpass/prepare.yaml commpass/deploy.yaml commpass/build.yaml
```

The playbooks themselves are cluster-agnostic: the same code runs against
any inventory.

## Typical flows

### From-scratch, dev workflow (you, on your laptop, fresh cluster)

```sh
# After instantiating a profile on the CloudLab portal:
#  (1) download the experiment manifest XML to:
#      cloudlab/manifests/<preset>.manifest.xml
#  (2) generate the inventory and bootstrap the cluster, one command each
#      from the repo root:
just inventory  basic-apt-r320-3        # produces ansible/inventories/basic-apt-r320-3.yaml
just bootstrap  basic-apt-r320-3        # preflight + prepare + deploy + build + discover

# (Manual equivalent, if you don't want to use `just`:)
cd ../cloudlab && uv run commpass-cloudlab inventory \
    --preset   presets/basic-apt-r320-3.json \
    --manifest manifests/basic-apt-r320-3.manifest.xml \
    --output   ../ansible/inventories/basic-apt-r320-3.yaml
cd ../ansible && ANSIBLE_INVENTORY=inventories/basic-apt-r320-3.yaml \
    ansible-playbook commpass/prepare.yaml commpass/deploy.yaml commpass/build.yaml commpass/discover.yaml
```

### Iterating on code

```sh
# Edit code locally, then push + rebuild:
ANSIBLE_INVENTORY=inventories/basic-apt-r320-3.yaml \
    ansible-playbook commpass/deploy.yaml commpass/build.yaml
```

`deploy.yaml` is rsync-based, so only changed files are transferred.
`build.yaml` is incremental.

### Artifact-evaluation path (no local dev box)

Set `auto_bootstrap: true` in the CloudLab preset. The profile's
startup script does the equivalent of:

```sh
ansible-playbook -i 'localhost,' -c local \
    -e base_dir=/local/commpass \
    -e commpass_repo=https://github.com/swystems/commpass.git \
    -e commpass_branch=<branch> \
    commpass/prepare.yaml commpass/bootstrap.yaml
```

...on every node, at boot. The reviewer SSHes in to a ready cluster.

### Ad-hoc commands across the cluster

Once an inventory is in place, every Ansible primitive works:

```sh
# Run an arbitrary shell command on every node
ANSIBLE_INVENTORY=inventories/basic-apt-r320-3.yaml \
    ansible all -m shell -a 'ibstat | head'

# Or on one node
ANSIBLE_INVENTORY=inventories/basic-apt-r320-3.yaml \
    ansible node1 -m shell -a 'ip -br addr show'
```

## Variables

The inventory must define these `vars` (the `commpass-cloudlab inventory`
command populates them automatically from a CloudLab manifest):

| Variable | Meaning | Default in generated inventory |
|---|---|---|
| `ansible_user` | SSH username on every node | derived from manifest (your CloudLab login) |
| `base_dir` | path to the commpass tree on each node | `/local/commpass` |
| `cluster_interface` | kept in the generated inventory for its schema; the plays detect the interface bearing `cluster_ip` and never read it | `if-experimental` |
| `build_preset` | which CMake preset to configure + build | `release` |

Play defaults (`bootstrap.yaml`), not in the generated inventory (its vars
are the four above, nothing else):

| Variable | Meaning | Default in the play |
|---|---|---|
| `commpass_repo` | git URL (only needed by `bootstrap.yaml`) | upstream |
| `commpass_branch` | branch/tag (only needed by `bootstrap.yaml`) | `dev` |

Per-host `cluster_ip` is set per node entry: it is the IP the discovery loop
of commpass uses to reach that peer.

## Electrode (NSDI'23) baseline

`electrode/` provisions the [Electrode](https://github.com/Electrode-NSDI23/Electrode)
Multi-Paxos/VR eBPF baseline as a comparison point for commpass. It is a
**separate environment** from commpass: it requires **Ubuntu 20.04 + manually-upgraded
mainline kernel 5.8.0**. Electrode's eBPF is BMC-derived and pinned to 5.8 (legacy
`bpf_map_def`, in-tree libbpf), which is why it can't run on commpass's 24.04 clusters.
Use the `electrode-utah-xl170-8` preset: 8 xl170 is the paper's max config, 7 replicas + 1
client (they evaluated 3/5/7 replicas + 1 client).

```sh
just electrode-prepare    electrode-utah-xl170-8           # kernel 5.8.0 + deps (reboots)
just electrode-fetch      electrode-utah-xl170-8           # git clone the source
just electrode-configure  electrode-utah-xl170-8 1         # NIC tuning (the shared nic_tuning role) + config.txt + codegen (f=1)
just electrode-build      electrode-utah-xl170-8 1         # kernel-src + eBPF + replica/client
just electrode-bootstrap  electrode-utah-xl170-8 1         # all four, in order
just electrode-run        electrode-utah-xl170-8 1 100000  # one experiment: replicas + client (n reqs), results, teardown
just electrode-stop       electrode-utah-xl170-8           # stop a running/crashed experiment, clean the NIC
```

`f` is a **positional** `just` argument (the second one): pass `1`, not `f=1`.
Just has no named recipe args, so `f=1` would set the parameter to the literal string
`"f=1"`. It selects the replica count: replicas = the first `2f+1` hosts in sorted
inventory order, and the next host is the client. So f=1 gives node1..3 replicas + node4
client, and f=3 gives node1..7 + node8. `f` must match between `configure`/`build` and `run`, since
`CLUSTER_SIZE` is compiled into the eBPF handler. `electrode-prepare`/`electrode-fetch`
take an optional second positional `--limit` target (default `all`) for testing on one
node first, e.g. `just electrode-prepare electrode-utah-xl170-8 node1`.
`configure` derives `config.txt`, the `CLUSTER_SIZE` (= 2f+1) define in
`xdp-handler/fast_common.h`, and the per-replica destination-MAC table `eths[]` in
`xdp-handler/fast_user.c` from the inventory, so the README's manual edits are automated.
`electrode-run` then drives a full experiment for you (start handler + replicas, run the
client for `n` requests, print its latency/throughput, tear down); the by-hand equivalent
is `sudo ./xdp-handler/fast <iface>`, `sudo taskset -c 1 ./bench/replica -c config.txt -m vr
-i <idx>`, `./bench/client -c config.txt -m vr -n <N>`.

Validated end-to-end on an instantiated `electrode-utah-xl170-8` cluster at **f = 1, 2, 3**
(3 / 5 / 7 replicas + 1 client).

## Beyond the basics

Of the patterns in the `ansible/` of `det-bypass`, three are here under other
names and one is not taken.

- Its `rdma.yaml` (modprobe checks, the subnet manager) is `commpass/rdma.yaml`
  (IPoIB bring-up and the RDMA smoke run).
- Its `collect_results.yaml` is the result files of the `commpass_run` role.
  The play writes them on the controller, so nothing is rsynced back.
- Its `isolation.yaml` (`isolcpus=`, `nohz_full=`, `rcu_nocbs=` on the kernel
  command line, a reboot) is `commpass/shield.yaml`. The library also isolates
  through cgroups at run time (`SystemConfiguration::isolation_level`).
- Its `cstates.max.yaml` (deep C-states off) is not here. `commpass/tune.yaml`
  with the `nic_tuning` role covers the coalescing, queue and governor tuning
  the measurements vary.
