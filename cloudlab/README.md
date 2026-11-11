# CloudLab tooling for commpass

A parameterized CloudLab profile, validated cluster-shape presets, and a
small Python CLI that ties everything to the Ansible playbooks under
`../ansible/`. All driven through `just` from the repo root.

## Layout

```
cloudlab/
|-- profile.py                       # parameterized GENI-Procedure profile
|-- presets/                         # the developer's cluster shapes (JSON, Pydantic-checked): the two
|   |                                #   hardware tiers (xl170-cleanup-9, r320-cleanup-9), the APT smoke
|   |                                #   shape, the DPU and 100 GbE shapes; docs/internal/getting-started/presets.md
|   |                                #   is the generated table (`just presets`)
|   `-- campaigns/                   # the paper's and the thesis's campaign shapes, each with the study it
|                                    #   served (`served`); kept as they were run, not shapes to build today
|-- preset.schema.json               # generated JSON Schema (just schema); referenced by each preset's $schema
|-- tools/                           # Python package: validator + manifest parser + inventory emitter
|   |-- models.py                    # Pydantic v2 schemas: Preset, ManifestNode, Inventory
|   |-- manifest.py                  # CloudLab manifest XML -> ManifestNode list
|   |-- inventory.py                 # ManifestNode list + Preset -> Inventory YAML
|   |-- matrix.py                    # the scenario matrix: cells, plan, run, render (see below)
|   |-- compare.py                   # two matrices cell by cell (just compare)
|   |-- records/                     # the record lines the benchmarks print, one parser per family
|   |                                # (docs/internal/reference/records.md is the page)
|   |-- fold_accept.py               # fold acceptance: compare two runs' record shapes from their result files
|   |-- results.py                   # the result file of a run: schema 1, assemble, summarize, validate
|   |                                # (docs/internal/reference/results.md is the page)
|   `-- cli.py                       # console-script entry (commpass-cloudlab)
|-- tests/                           # the tooling's pytest suite
|-- results/
|   `-- schema.json                  # generated JSON Schema of the result file (results schema)
|-- typings/                         # local stubs for geni.* (CloudLab-runtime-only)
|   `-- geni/                        # portal.pyi and the rspec stubs
|-- manifests/                       # gitignored: downloaded experiment manifests
|-- pyproject.toml                   # uv-managed; Python 3.14, pydantic 2, basedpyright
`-- README.md
```

## One-time setup

```sh
# From the repo root:
just setup              # cd cloudlab && uv sync
```

This creates `cloudlab/.venv/`, installs pydantic + basedpyright, and
makes the `commpass-cloudlab` console script available via `uv run`.

Requirements: `uv >= 0.5`, `just >= 1.0`, Python 3.14 (`uv` will fetch
it automatically if it's not on `PATH`).

## Daily workflow: one preset, one inventory, one cluster

The four-step shape:

```
1. Instantiate the profile on CloudLab with a preset's parameters.
2. Download the experiment manifest XML.
3. Generate an Ansible inventory from manifest + preset.
4. Drive Ansible (prepare / deploy / build / discover) against the inventory.
```

### 1. Upload the profile (once per CloudLab account)

1. Sign in at <https://www.cloudlab.us>.
2. *Experiments* -> *Create Profile*.
3. Paste `cloudlab/profile.py` into the GENI-Procedure source field.
4. Name it `commpass`, save, optionally make sharable from your project.

You only do this once. Future instantiations click *Instantiate* on the
saved profile and pick parameters from the form.

### 2. Instantiate with a preset's params

Open `presets/<preset-name>.json`. The `params` block has every value
the portal form expects. Copy them in and hit *Create*. Examples:

| Preset | Hardware | Cluster | Nodes | NIC | Use case |
|---|---|---|---|---|---|
| `basic-apt-r320-3`        | `r320`        | Apt          | 3 | Mellanox ConnectX-3 + shared 56 Gbps IB | dev, smoke tests, RDMA-on-IB correctness |
| `perf-utah-xl170-3`       | `xl170`       | Cloudlab Utah    | 3 | Mellanox ConnectX-4 Lx 25 GbE | discover + RoCE bring-up tests |
| `perf-utah-xl170-5`       | `xl170`       | Cloudlab Utah    | 5 | Mellanox ConnectX-4 Lx 25 GbE | AF_XDP zero-copy perf, mid-scale Multi-Paxos / VR |
| `perf-clem-r6525-5`       | `r6525`       | Cloudlab Clemson | 5 | Mellanox ConnectX-5 100 GbE   | peak consensus throughput, AMD EPYC 128 threads |
| `dpu-clem-r7525-3`        | `r7525`       | Cloudlab Clemson | 3 | ConnectX-5 + **BlueField-2** Dx | DPU position paper (everyday) |
| `dpu-powder-d760hgpu-2`   | `d760-hgpu`   | Powder           | 2 | **BlueField-3 ConnectX-7** + H100 | bleeding-edge DPU demo (scarce) |
| `electrode-utah-xl170-8`  | `xl170`       | Cloudlab Utah    | 8 | Mellanox ConnectX-4 Lx 25 GbE | Electrode NSDI'23 baseline (Ubuntu 20.04 + kernel 5.8; 7 replicas + 1 client) |
| `sm-r320-9` (a campaign, `presets/campaigns/`) | `r320`        | Apt          | 9 | Mellanox ConnectX-3 FDR IB (native) | distributed shared memory (`just dsm`): ABD message-passing vs CAS-ABD one-sided RDMA, up to f=4 |

Open the portal's experiment view; wait for it to report *Ready*.

### 3. Download the manifest + generate the inventory

```sh
# From the repo root:
mkdir -p cloudlab/manifests
# Save the manifest XML from the portal's "Manifest" tab to:
#   cloudlab/manifests/<preset-name>.manifest.xml
# Then:
just inventory <preset-name>
# Generates ansible/inventories/<preset-name>.yaml
```

`just inventory <preset>` is shorthand for
`uv run commpass-cloudlab inventory --preset ... --manifest ... --output ...`.
It runs the parser, validates the preset against the Pydantic model, and
writes the inventory with every node's SSH hostname, experimental IP,
correct `ansible_user`, `base_dir`, `cluster_interface`, and
`build_preset`.

### 4. Drive Ansible

```sh
just bootstrap <preset>     # preflight + prepare + deploy + build + discover
# or, when iterating on code:
just iterate <preset>       # deploy + build
# or, individually:
just prepare <preset>
just deploy <preset>
just build <preset>
just discover <preset>
```

After `discover` succeeds, every node has commpass at the latest local
state and `examples/discover` has confirmed they can find each other.

## Auto-bootstrap path (artifact-evaluation reviewers)

Set `auto_bootstrap: true` in the preset (or the portal form) before
instantiation. Each node's startup script then:

1. Installs ansible + git + rsync.
2. Clones `commpass_repo` at `commpass_branch` to `/local/commpass`.
3. Runs `ansible/commpass/prepare.yaml + ansible/commpass/bootstrap.yaml` locally on the node.

Checked by `cloudlab/tests/test_profile.py`: the playbooks the startup command
names must exist under `ansible/`. A play that moves would otherwise leave the
command naming its old place.

After ~5 minutes of instantiation, every node has commpass at the right
branch, built. SSH in and run benchmarks. Zero dev-box involvement.

This is the path an artifact-evaluation reviewer takes; it's also handy
for one-click reproductions of evaluation runs by anyone.

## Validation

Every preset is checked by a Pydantic v2 model (`tools/models.py`):

```sh
just validate                       # validate every preset (presets/ and presets/campaigns/), offline
just validate-remote                # the same, asking each preset's repository for its branch or tag
                                    #   (COMMPASS_REMOTE=git@github.com:swystems/commpass.git stands in for the HTTPS URL of the private repository)
just presets                        # regenerate docs/internal/getting-started/presets.md
just validate-one basic-apt-r320-3  # validate just one
```

Validation enforces:

- `name`: lowercase-dash-name, used as the inventory filename.
- `params.node_count`: 2..32 (covers the 3-server + 16-single-process-client
  split with headroom, and leaves room for future bigger sweeps).
- `params.hardware`: non-empty string.
- `params.os_image`: must be a CloudLab URN (`urn:publicid:IDN+...+image+...//...`) or the placeholder `FILL_ME_IN`.
- `params.experiment_subnet_octet`: 1..254 (avoid `0` and `255`).
- `params.build_preset`: one of `debug`, `release`, `asan`, `tsan`, `ubsan`.
- No extra fields (`additionalProperties: false`).

The JSON Schema (for editor autocomplete + inline validation) is checked
in at `cloudlab/preset.schema.json` and every preset references it via
`"$schema": "../preset.schema.json"`. Regenerate it after changing the
Pydantic model:

```sh
just schema             # rewrites cloudlab/preset.schema.json
```

## Type checking

```sh
just typecheck
```

Runs `basedpyright` over `tools/` and `profile.py`. The `geni.*` imports
in `profile.py` resolve against local stubs under `typings/` (the
`geni-lib` package on PyPI is Python-2-only; we don't try to install it).

Configuration lives in `pyproject.toml` under `[tool.basedpyright]`.

## Adding a new preset

1. Copy an existing preset:

   ```sh
   cp presets/basic-apt-r320-3.json presets/<new-name>.json
   ```

2. Edit `name`, `description`, `cluster_hint`, `use_for`, and the `params`
   block.

3. Validate before committing:

   ```sh
   just validate-one <new-name>
   ```

4. Commit. Cite by name in the thesis:
   *"Section 5.X was run on the `<new-name>` preset
   (`cloudlab/presets/<new-name>.json`)."*

## Adding a new CloudLab cluster

The parameterized `profile.py` is cluster-agnostic: it takes hardware,
OS image, and topology as parameters. Adding a new cluster only requires
a new preset:

1. Find the hardware class name on
   <https://www.cloudlab.us/portal-hardware.php>.
2. Find a CloudLab disk-image URN for the cluster (stock Ubuntu URNs
   like `urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU24-64-STD`
   work universally; custom images are cluster-bound).
3. Write a new preset; validate; instantiate.

## Notes / gotchas

- **The InfiniBand link layer has no IP unless IPoIB is configured**.
  The `cluster_interface` in the inventory is always the experimental
  Ethernet (`if-experimental` in the profile). Discovery uses UDP, which
  needs IP; the RDMA backend then enumerates `mlx4_0` (or `mlx5_0`)
  independently via libibverbs. `just rdma <preset>` addresses the IPoIB
  netdev on the experiment's own subnet. The subnet is
  `10.<64 + h % 64>.<h' % 256>` from a hash of the inventory's name;
  `ipoib_plane_subnet` in the inventory's vars overrides it. The reason is
  that the InfiniBand fabric is shared with every other experiment on the
  cluster. Two experiments on the apt fabric that both address 10.10.99.x
  see each other's nodes: a stranger answers a ping and no datagram reaches
  the peer.
- **`*_kernel` routines will throw on the RDMA backend**. The framework
  picks RDMA when every peer supports it; `is_kernel_action_supported()`
  returns `false` there. For kernel-side experiments, use a Mellanox
  Ethernet preset (`perf-utah-xl170-5`, ConnectX-4 Lx; or
  `perf-clem-r6525-5`, ConnectX-5) and set `Options::backend` to AF_XDP
  in the example.
- **APT images sometimes ship without a running subnet manager**. If
  `ibstat` reports `Port 1: Active` but `SM lid: 0`, run `sudo opensm -B`
  on one node: it gives every port a LID.
- **The custom `swarm-kv-24.04` image is APT-specific**. On Wisconsin /
  Clemson / Utah, use a stock Ubuntu URN and let `prepare.yaml` install
  deps, which adds ~5 min to instantiation. If you want a custom image on
  another cluster, build it once on that cluster and reference the new
  URN in the preset.
- **`/local/` is the chosen base_dir**. It is CloudLab's per-node fast-disk
  mountpoint, with no NFS interference. `prepare.yaml` and `bootstrap.yaml`
  both ensure it's writable before writing.
- **`electrode-utah-xl170-8` is not a commpass cluster**. It uses
  `UBUNTU20-64-STD` + a manual mainline-5.8 kernel for the Electrode
  NSDI'23 baseline (its eBPF is pinned to 5.8). Provision it with the
  `electrode-*` recipes / `ansible/electrode/` playbooks, not the commpass
  ones: commpass needs 24.04 (g++-13). Its `commpass_*` / `build_preset`
  preset fields are unused. The node-count cap is 32 (`tools/models.py`).

## Why each tool

| Tool | Why |
|---|---|
| **uv** | Reproducible Python env; Python 3.14 auto-fetched if absent; faster than pip. |
| **pyproject.toml** | Standard PEP 621 metadata; usable by uv, pip, hatch (no lock-in to uv). |
| **Pydantic v2** | Run-time validation of preset JSON, auto-generated JSON Schema, IDE autocomplete; native Python typing. |
| **basedpyright** | Stricter pyright fork; catches misuse of the tools and of `geni.*` via local stubs. |
| **just** | Single-file task runner; canonicalises the prepare/deploy/build/discover loop into one-word commands. |
| **Ansible** | Push-based, agent-less configuration management; matches `det-bypass` and other research clusters. |
| **JSON for presets** | Universal, editor-friendly, schema-validatable, no parser surprises. |
| **Result files** | One JSON per benchmark run against a versioned schema (`results/schema.json`). The `commpass_run` role writes it from the programs' record lines plus the commit, the variables and the nodes' probed state. `results summarize` prints what a figure reads. |

## Scenario matrix

`just vm-matrix` (the Vagrant cluster) and `just matrix <preset>` (a CloudLab
cluster) probe every host with `capabilities.yaml`. They run every cell of
`tools/matrix.py` the tier can support and write the tier's matrix file,
`.matrix/baselines/<tier>.md`. git ignores that directory. `COMMPASS_BASELINES`
names another one, relative to the root, for whoever keeps the files.

A cell is one playbook with fixed variables on one backend. It ends as pass,
fail or unsupported. An unsupported cell carries its reason:

- too few hosts,
- no RDMA device,
- a soft-RoCE device where a cell needs a hardware NIC,
- no io_uring,
- no IPoIB netdev,
- another tune state,
- a VM-only cell on a tier,
- no probe.

The `warn` status stays defined for an informational cell, whose failure is
reported and never fails the run. No cell is informational today, so the
rendered file counts pass, fail, warn and unsupported with warn at zero.

The hosts table of the rendered file carries each node's RX queue count and
the last state of the tuning play: `stock`, `tuned` or `default`. A probe
without these columns reads `unknown`. So two matrices can be compared knowing the
state they ran in. Its `isolated cores` column is what the shield play left
on each host (`/sys/devices/system/cpu/isolated`; `-` on a stock host).

A host without a probe (the fetch failed, the host is down) makes every cell
it would take part in unsupported, hardware-dependent or not. A host the
probe could not reach is not trusted to run anything.

Participants are the first `hosts` names of the inventory in natural order
(`node2` before `node10`). That is the order the plays slice with
`community.general.version_sort`; `primitives.yaml` takes the first three of
the inventory as listed. The rendered matrix carries, per cell, the variables
the play actually ran with.

Per-hardware overrides are keyed on the preset's `params.hardware`, never on
a preset name. The `vr f=1, primary killed` cells carry the only ones: the
request count on the xl170 and the r320. No cell carries one for the
InfiniBand plane. The port follows the netdev, so the register cells run over
the cluster LAN on every tier, the r320's RoCE port included. The native
InfiniBand plane is its own pair of cells,
`registers, message plane, IPoIB [rdma]` and
`registers, one-sided plane, IPoIB [rdma]`. They need a hardware RDMA NIC and
a host with an IPoIB netdev (`CAP_IPOIB`, the probe's `ipoib` fact). The
netdev may be up or down, since `dsm.yaml` brings it up.

The cells whose plays default to every inventory host (`ukharon.yaml`,
`dsm.yaml`) pass `node_count`. So a cell is the same scenario on a four-node
and a nine-node tier.

What the cells pin, where the name does not say it:

- `pingpong verify, window 64 [afxdp]` keeps 64 verified pings in flight over
  AF_XDP. It pins who owns a frame across a re-transmit, which bites with
  zero-copy on the xl170. The cell pins both parties to the last core of the
  host (`pin_core: last`). Unpinned, the scheduler may put the process on the
  interrupt core of a tuned tier or elsewhere, and the cell turns bimodal:
  15.5 against 6.4 µs on the r320.
- `pingpong [io_uring]` runs the ping-pong over the io_uring example backend
  where the probe's `io_uring` fact is true (`CAP_IO_URING`). That takes
  liburing on the host and a kernel that allows io_uring. The cell is
  unsupported elsewhere.
- `pingpong verify, two instances in one process [udp]` runs
  `pingpong --pair` on one host through `single.yaml`. Both parties are two
  instances of one process over the loopback, with verified echoes. It needs
  no capability, so every tier runs it.
- The `ukharon pull, register plane` cells run the paper's register detector
  on every backend, three nodes, no kill, as the `ukharon ring FD` cells do.
  The detector is `--plane register`: one word register per node, the
  heartbeat a local write, the monitor a remote read.
- The `ukharon ring FD, kernel twin` cells run the detector's kernel twin
  over UDP and AF_XDP, the two backends with an XDP hook, three nodes, no
  kill. The twin is the ring on the kernel-side receive with the deadline
  rule (the paper's `ukharon_pure`).
- The `ukharon_tpure_fp, kernel timer` cells run the detector resident in the
  kernel through the probe's play, on two hosts of the same two backends. The
  example has that detector as the paper's probe alone.
- `primitives [udp|afxdp|rdma]` runs the baseline's instrument on three
  hosts: the round trips of every primitive, the `PRIM-DONE` line asserted.
  The baseline itself is `analysis/milestone/actions.sh`.
- `registers, message plane, clean program [udp|rdma]` runs the paper's short
  ABD program on the current API (`examples/clean/c_abd`). It goes through
  the register play's `binary` variable, with the same load and the same
  line. `vr f=1, clean program [udp|rdma]` does the same for the short VR
  program (`examples/clean/c_vr`) through the VR play.
- The `registers, message plane, killed replica` cells run the killed-replica
  scenario on the message plane of every backend. The engine's give-up marks
  the killed fourth node unreachable and the quorum of three carries the
  load. That holds on soft-RoCE too: the replica's loop serves the message
  plane, not its NIC. With one replica dead the writer needs every live one.
  So the cell also pins that a client's own bookkeeping never holds its loop
  for the liveness bound of the engine. The example sorts its million latency
  samples off the loop thread while the loop keeps serving. On the loop
  thread, the sort of a debug build on the VM takes about a second, which
  reads as the reader's silence.
- `registers, one-sided plane, killed replica [rdma]` runs the one-sided
  registers on four hosts and kills the fourth, a pure replica. The kill
  comes three seconds after the replica printed its `DSM-READY` line
  (`kill_node` and `kill_after_s` of `dsm.yaml`). The run role launches the
  killer beside the replica (`tools/kill_after_ready.py`), so its clock is
  the replica's, not ansible's. A kill task of the play can fall after a fast
  RDMA load. The line is a record, printed at every log level: a release
  build never prints an INFO line, so the kill cannot key on one. `abd`
  sleeps 2 s between its readiness and its load, so the kill lands 1 s into
  it. The load is 1 000 000 operations so that it is still running then on
  every tier. At the xl170's 32 k ops/s a 2000-op load ends in 61 ms. On the
  r320 (about 100 k ops/s writing and 210 k reading on either plane) 200 000
  ops end in 1 to 2 s. The quorum of the survivors carries the active nodes,
  whose `DSM-PEERS ... unreachable=1` line the play asserts. The cell needs a
  hardware RDMA NIC (`CAP_RDMA_HW`, derived from the probe's device names).
  Soft-RoCE keeps serving one-sided reads for a killed process while requests
  keep flowing. So no completion ever names the peer dead on the VM, where
  the cell is unsupported with that reason.
- `broadcast fan-out, multicast off [rdma]` runs `fd` with the broadcast
  probe's flags on three nodes with `COMMPASS_RDMA_MULTICAST=off`. It pins
  that the RDMA unicast loop survives its second completion.
- `broadcast fan-out, multicast group [udp]` runs the same detectors on three
  nodes with `udp_multicast_group: 239.255.13.254`. The UDP backend joins the
  group and multicasts to it. The cell checks that IGMP-joined groups cross
  the libvirt network and the tiers' switches.
- `vr f=1, multicast group [udp]` runs VR with the group, its primary
  multicasting by default. The A/B measures it against the unicast loop.
- The `vr f=1, primary killed` cells run VR on four hosts with view 0's
  primary SIGKILLed three seconds after its banner, one second into the load.
  The load is eight logical clients: 200 000 requests on the VM, 2 000 000 on
  the xl170 and the r320, so it outlasts the kill at their pace. The backups'
  view timer elects the second replica and the clients' retransmissions
  rotate to it. The play asserts the view-change line of a surviving replica,
  the primary-change line of every client and the clients' `VR-RESULT`.
- `atomics, four in flight [rdma]` runs the atomic smoke with
  `inflight=true`, which asserts its `ATOMIC-INFLIGHT … ok=1` line. Four
  one-sided reads are posted to one peer at once, the depth the RC pairs
  allow.
- `unit tests (asan)` and `unit tests (tsan)` build their preset on the VM
  and run the suite under it. Both are gates. The library runs on one thread,
  which is what lets the TSan cell be one.
- `cpu: config_options` runs the `cpu` example with an explicit core,
  `HIGH_PERFORMANCE` and the `high` power level on every tier, and on the
  hardware tiers the data NIC's queue 0 too. Its `--interface {iface}` names
  the first host's interface from the capabilities, substituted by
  `run_cell` (any cell may use the placeholder).

The command exits non-zero when any cell failed: `just vm-matrix` is the
per-change gate.

Before every cell the runner reaps the hosts (`pkill -f '[/]examples/'` over
the inventory, its failure ignored). A cell whose play hit its timeout leaves
its processes running, and the next cells on those nodes would fail to bind
the port. One stalled ping-pong can cost a matrix seven cells. A cell whose
play exits 4 is retried once: a host was unreachable, which on a loaded
controller is a DNS or SSH hiccup, not a fault of the tree. A cell whose play
timed out with no output at all never started, and is retried once too. The
verdict's reason names the retry. A node really down fails twice. A play that
ran and stalled keeps its transcript and is not retried.

Per-cell logs go to `.matrix/<tier>/logs/`, and a timed-out cell keeps the
partial transcript. A cell of a play on the `commpass_run` role (`vr`, `dsm`,
`load`, `abd_ycsb`, `ukharon`, `ukharon_fp`) writes its run's result file
beside its log, `.matrix/<tier>/logs/<cell>.json`. The log's second line
names it (`docs/internal/reference/results.md`). `primitives.yaml` is on the
role too, but its cell is passed no `results_file`: the baseline's runs write
theirs through `analysis/milestone/actions.sh`. Pass a regex to run a subset:
`just vm-matrix "registers"`, `just matrix <preset> "registers"`.

Two matrices are compared with `just compare <tier> [ref|file]`
(`commpass-cloudlab compare`). Give a file when the record is untracked:
`just compare vm .matrix/vm/saved.md`. The comparison is cell by cell, after
mapping renamed cells (`--rename`) and declaring the cells the tree adds
(`--new 'scenario [backend]'`, repeatable). A declared cell that was absent
before and is `pass` or `unsupported` after is listed and is not a
difference. An undeclared added cell is a difference, and so is a declared
one that failed. A declaration naming a cell the earlier file has is refused.

The comparison runs only when the hosts ran in the same state: the same RX
queue count and the same tune-state class. `stock` and `default` are one
class: default is the recorded stock state put back. When both files carry
the `Node tuning` table, the MTU, governor, coalescing and socket buffers
must match too. Otherwise `compare` refuses (exit 2); `--force` compares
anyway and prints the differences. A cell may declare the state it needs
(`Cell.needs_state`). The tier marks it unsupported, naming the host and its
state, when a participant is in another.
