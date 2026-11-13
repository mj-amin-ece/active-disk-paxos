# commpass: task runner.
#
# Run `just` (no args) to list available commands.
# Run `just <command> --help` for individual flags.

set shell := ["bash", "-cu"]

# Recipes of your own, kept out of the repository: `local.just` at the root is ignored by git and read when present.
import? 'local.just'

# Where a tier's matrix file is written and read: a directory relative to the root. The default is under `.matrix/`,
# which git ignores. Set COMMPASS_BASELINES to keep the files elsewhere.
baselines := env_var_or_default("COMMPASS_BASELINES", ".matrix/baselines")

# Default: list available recipes.
default:
    @just --list

# ---------------------------------------------------------------------------
# CloudLab tooling (Python; uv-managed)
# ---------------------------------------------------------------------------

# Install / sync the CloudLab Python tooling (one-time, then re-run after dep changes).
setup:
    cd cloudlab && uv sync

# Validate every preset (cloudlab/presets/ and cloudlab/presets/campaigns/), offline.
validate:
    cd cloudlab && uv run commpass-cloudlab validate --all

# Validate every preset and ask each preset's repository whether its branch or tag exists (the network).
validate-remote:
    cd cloudlab && uv run commpass-cloudlab validate --all --remote

# The file of a preset by name, under presets/ or presets/campaigns/ (empty when neither has it).
_preset name:
    @cd cloudlab && { ls presets/{{name}}.json presets/campaigns/{{name}}.json 2>/dev/null | head -1; true; }

# Validate one preset file.
validate-one preset:
    cd cloudlab && uv run commpass-cloudlab validate --preset "$(just _preset {{preset}})"

# Regenerate cloudlab/preset.schema.json from the Pydantic model. Presets
# reference it via "$schema" for editor autocomplete + validation.

# Regenerate cloudlab/preset.schema.json from the Pydantic model.
schema:
    cd cloudlab && uv run commpass-cloudlab schema --output preset.schema.json

# Regenerate the presets page (docs/internal/getting-started/presets.md): the developer's presets, the
# campaigns and what each served. A test pins the page to this output.

# Regenerate the presets page from the preset files.
presets:
    cd cloudlab && uv run commpass-cloudlab presets --output ../docs/internal/getting-started/presets.md

# Generate an Ansible inventory from a preset + a downloaded manifest XML.
# Manifest is expected at cloudlab/manifests/<preset>.manifest.xml.

# Generate the Ansible inventory of a preset from its downloaded manifest.
inventory preset:
    cd cloudlab && uv run commpass-cloudlab inventory \
        --preset   "$(just _preset {{preset}})" \
        --manifest manifests/{{preset}}.manifest.xml \
        --output   ../ansible/inventories/{{preset}}.yaml

# Type-check the CloudLab tooling.
typecheck:
    cd cloudlab && uv run basedpyright

# ---------------------------------------------------------------------------
# Ansible, against the inventory a preset names.
#
# Playbooks are split by project: ansible/commpass/ (commpass itself) and
# ansible/electrode/ (the Electrode NSDI'23 baseline). ansible.cfg and
# inventories/ are shared at ansible/. The one recipe that runs a commpass play
# is `_play` below. It `cd`s to ansible so the shared config + inventories
# resolve, then picks the preset's inventory (the Vagrant cluster's two for the
# preset `vm`). It appends the extra words as given. Every public recipe is a
# thin shape over it: its positionals become `-e` words, and a trailing `extra`
# parameter passes further `-e` words through.
# A recipe with many parameters writes that call under its header, one `-e` word a line.
# The backslash after the colon continues the header, so those lines are the dependency and not a body.
# The extra words travel as a recipe argument, not through a shell, so a JSON
# extra var keeps its quotes: `just vr xl170-cleanup-9 udp 1000 1 10 1 "" "" 1 "" "-e pin_core=3"`.
#
# Ansible runs inside the uv-managed cloudlab/ environment so its version
# is pinned alongside the rest of the Python tooling; `uv --project cloudlab`
# locates the venv.
# ---------------------------------------------------------------------------

# A commpass play against a preset's inventory, with the extra words as given.
_play preset playbook extra="":
    #!/usr/bin/env bash
    set -eu
    if [ "{{preset}}" = "vm" ]; then
      test -f "{{vm_inventory}}" || { echo "VM inventory missing: run 'just vm-up' first"; exit 1; }
      inventory="-i ../{{vm_inventory}} -i inventories/vm.yaml"
    else
      inventory="-i inventories/{{preset}}.yaml"
    fi
    cd ansible && uv --project ../cloudlab run ansible-playbook $inventory commpass/{{playbook}} {{extra}}

# Verify every node's experiment-LAN link + full ping mesh. Fails fast,
# naming the broken node with a ticket-ready diagnostic, instead of letting
# discovery deadlock the whole cluster on one dead link.

# Check every node's experiment-LAN link and the full ping mesh.
preflight preset extra="": (_play preset "preflight.yaml" extra)

# Install dependencies on every node in the cluster.
prepare preset extra="": (_play preset "prepare.yaml" extra)

# rsync the local commpass source to every node.
deploy preset extra="": (_play preset "deploy.yaml" extra)

# Build commpass on every node with the inventory's CMake preset.
build preset extra="": (_play preset "build.yaml" extra)

# Run examples/discover concurrently on every node (smoke test).
discover preset extra="": (_play preset "discover.yaml" extra)

# Bring IPoIB up on each node and run examples/discover over the IB port.
# Use this on CloudLab r320 (ConnectX-3 VPI) where the experimental LAN is
# wired to port 2 (Ethernet) but port 1 (IB) is the one we want for RDMA.

# Bring IPoIB up on each node and run examples/discover over the InfiniBand port.
rdma preset extra="": (_play preset "rdma.yaml" extra)

# Run examples/pingpong (first two nodes ping-pong, rest are bystanders).
# Exercises the actual data path over the selected backend: use it to
# confirm RoCE/IB really moves data, not just that QP bring-up succeeds.

# Run examples/pingpong: the first two nodes exchange pings over the data path.
pingpong preset iterations="10000" extra="": (_play preset "pingpong.yaml" ("-e iterations=" + iterations + " " + extra))

# Run examples/vr (fail-free Multi-Paxos) across the first 2f+1 nodes plus `clients` client nodes.
# `f` is the fault tolerance (1/2/3 with one client -> 4/6/8 nodes); backend = udp|afxdp|rdma|auto.
# Sweep `load` for the throughput-latency curve. `flags` selects the measured
# configuration: "" (lean), "--log", "--log --execute-replicas --commit-broadcast".

# Run examples/vr on 2f+1 replicas plus `clients` client nodes.
vr preset backend="udp" requests="100000" load="1" retransmit="10" f="1" results="" pin="" clients="1" flags="" extra="": \
        (_play preset "vr.yaml" (
            "-e f=" + f
            + " -e backend=" + backend
            + " -e requests=" + requests
            + " -e load=" + load
            + " -e retransmit_ms=" + retransmit
            + " -e results_file=" + results
            + " -e pin_core=" + pin
            + " -e clients=" + clients
            + " -e vr_flags='" + flags + "' "
            + extra
        ))

# Run the operational failure detector (examples/fd) across every node in the inventory.
# `flags` is the variant (the table in docs/internal/examples.md; the default is the
# ring on the send plane with freeze detection). The backend is udp|afxdp|rdma|auto.
# `hb` and `check` are the detector's intervals in ms (fractional ok; for a deadline variant, `check` is the deadline).
# `duration` is how long to let it run. `kill_node` is the sorted-inventory index of a node
# that will SIGKILL ITSELF `kill_after` seconds in (empty = no induced failure).
# The flag set travels as a JSON extra var: ansible splits a plain `-e k=v` on spaces.

# Run the failure detector (examples/fd) on every node, optionally killing one.
ukharon preset backend="udp" hb="100" check="250" duration="10" kill_node="" kill_after="3" results="" pin="" flags="--topology ring --plane send --detect freeze --sender threads" isolation="" extra="": \
        (_play preset "ukharon.yaml" (
            "-e '{\"fd_flags\": \"" + flags + "\"}' -e isolation=" + isolation
            + " -e backend=" + backend
            + " -e hb_ms=" + hb
            + " -e check_ms=" + check
            + " -e duration=" + duration
            + " -e kill_node=" + kill_node
            + " -e kill_after=" + kill_after
            + " -e results_file=" + results
            + " -e pin_core=" + pin
            + " " + extra
        ))

# FALSE-POSITIVE rate probe (examples/fd --probe) on the first two inventory
# nodes (each monitors the other). `flags` is the probe variant (default: the
# ring on the send plane with freeze detection). `hb_us` and `x_us` are MICROSECONDS.
# `x_us` is the swept check or timeout interval. Runs `run_s` seconds, then the
# binaries self-terminate after printing FD-FP-SUMMARY.

# Run the false-positive probe (examples/fd --probe) on two nodes for `run_s` seconds.
ukharon-fp preset backend="udp" hb_us="50" x_us="1000" run_s="20" flags="--topology ring --plane send --detect freeze --probe" isolation="none" results="" extra="": \
        (_play preset "ukharon_fp.yaml" (
            "-e backend=" + backend
            + " -e hb_us=" + hb_us
            + " -e x_us=" + x_us
            + " -e run_s=" + run_s
            + " -e '{\"fd_flags\": \"" + flags + "\"}' -e fd_isolation=" + isolation
            + " -e results_file=" + results
            + " " + extra
        ))

# Run examples/abd (the register benchmark on CAS-ABD) across all inventory nodes.
# `mode` is auto|message|onesided. `ipoib=true` routes the run over the IPoIB
# plane on r320 (run `just rdma <preset>` first). `timeout` is the per-run
# wall-clock budget: active nodes serve on after printing DSM-RESULT, so it is
# `timeout` that ends them. Lower it for short sweep points. `nodes` is the
# cluster size: 0 (default) uses every inventory host, n > 0 uses only the
# first n. Every node in the peer list is a replica, so this sweeps the quorum
# (nodes=3 -> quorum 2, nodes=9 -> quorum 5). Writers + readers must fit in it.

# Run examples/abd (the register benchmark on CAS-ABD) on the first `nodes` hosts.
dsm preset backend="udp" mode="auto" writers="1" readers="1" ops="10000" ipoib="false" results="" timeout="320" nodes="0" extra="": \
        (_play preset "dsm.yaml" (
            "-e backend=" + backend
            + " -e dsm_mode=" + mode
            + " -e writers=" + writers
            + " -e readers=" + readers
            + " -e ops=" + ops
            + " -e use_ipoib=" + ipoib
            + " -e results_file=" + results
            + " -e run_timeout=" + timeout
            + " -e node_count=" + nodes
            + " " + extra
        ))

# Run examples/abd_ycsb or examples/abd_classic (SWARM-style YCSB workloads)
# in the SWARM PROCESS SPLIT. The first `servers` nodes each run ONE member
# process (hosts the replicas, serves, votes). Every node behind them runs
# `client_procs` client processes (issue ops, host nothing, quorum-neutral) on
# ports port_base+0 and up. So `nodes=7 servers=3 client_procs=4` is 3 members +
# 16 clients. The quorum is a majority of the MEMBERS alone. `binary` selects the
# algorithm: abd_ycsb is CAS-ABD over the register primitives, abd_classic is
# install-if-greater ABD on raw routines, which ignores mode/registers/dist/payload.
# `get_pct` is the YCSB get share (50 = workload A, 95 = B). `dist` is
# zipf|uniform (zipf is YCSB's theta = 0.99). `payload` is 2|16|64|128|256|504
# bytes (mode=onesided requires 2; 504 is the message plane's cas ceiling).
# `warmup` is the unrecorded operations each client process runs before its measured
# ops. Both binaries take it; the dump and every summary field exclude it; 0 means
# no warm-up. The afxdp backend needs client_procs=1 (one process per host).
# Each client process dumps every op's kind+latency to <dump_dir>/<name>.csv on its own disk.
# `results_dir` (a CONTROLLER directory) makes the play fetch those dumps, which
# the latency-CDF figures are drawn from. The play also fetches each member's log
# under <results_dir>/member-logs/, which is what a failed cell is diagnosed from.
# `results` saves the summary JSON as in `just dsm`.

# Run a YCSB workload (abd_ycsb or abd_classic) in the member and client process split.
abd-ycsb preset binary="abd_ycsb" backend="udp" mode="auto" get_pct="95" registers="64" dist="zipf" ops="10000" warmup="0" payload="2" servers="3" client_procs="4" port_base="13300" ipoib="false" results="" results_dir="" timeout="320" nodes="0" extra="": \
        (_play preset "abd_ycsb.yaml" (
            "-e binary=" + binary
            + " -e backend=" + backend
            + " -e ycsb_mode=" + mode
            + " -e get_pct=" + get_pct
            + " -e registers=" + registers
            + " -e dist=" + dist
            + " -e ops=" + ops
            + " -e warmup=" + warmup
            + " -e payload=" + payload
            + " -e servers=" + servers
            + " -e client_procs=" + client_procs
            + " -e port_base=" + port_base
            + " -e use_ipoib=" + ipoib
            + " -e results_file=" + results
            + " -e results_dir=" + results_dir
            + " -e run_timeout=" + timeout
            + " -e node_count=" + nodes
            + " " + extra
        ))

# Run examples/adp_ycsb: one point of the latency-throughput curve of the Active
# Disk Paxos register (examples/protocols/active_disk_paxos_core.h). The first
# `servers` nodes each run one member process. The first `clients` nodes behind
# them (0 = all of them) run `client_procs` client processes, and each client
# process keeps `outstanding` operations in flight in a closed loop. `get_pct`
# is the read share: 100 = only reads, 0 = only writes, 50 = the mix. `reads` is
# ranked (the paper's read) or fast (a one-round survey first). The afxdp
# backend needs client_procs=1. `results` saves the result file and
# `results_dir` fetches the latency dumps, as in `just abd-ycsb`. The sweep over
# configurations and loads is analysis/adp/campaign.py.

# Run one load point of the Active Disk Paxos register benchmark.
adp-ycsb preset backend="udp" get_pct="50" servers="3" clients="0" outstanding="1" reads="ranked" registers="1024" dist="uniform" ops="50000" warmup="5000" payload="16" client_procs="1" port_base="13400" ipoib="false" results="" results_dir="" timeout="320" nodes="0" extra="": \
        (_play preset "adp_ycsb.yaml" (
            "-e backend=" + backend
            + " -e get_pct=" + get_pct
            + " -e servers=" + servers
            + " -e clients=" + clients
            + " -e outstanding=" + outstanding
            + " -e reads=" + reads
            + " -e registers=" + registers
            + " -e dist=" + dist
            + " -e ops=" + ops
            + " -e warmup=" + warmup
            + " -e payload=" + payload
            + " -e client_procs=" + client_procs
            + " -e port_base=" + port_base
            + " -e use_ipoib=" + ipoib
            + " -e results_file=" + results
            + " -e results_dir=" + results_dir
            + " -e run_timeout=" + timeout
            + " -e node_count=" + nodes
            + " " + extra
        ))

# Run examples/register_load (saturation study of the RAW register primitives)
# across all inventory nodes. It is the primitive-level complement of `just dsm`,
# which measures the ABD algorithm and therefore spreads its load over a
# quorum. The first `clients` nodes (lowest IPs) run a closed loop of op =
# read|write|cas against target = one|self|spread; the rest are pure servers.
# One operation is in flight per client, so `clients` IS the offered
# concurrency: sweep it for the saturation curve. `target=one` hammers the
# HIGHEST-IP node, which the play keeps a pure server (so clients < nodes).
# `mode` is message|onesided (no `auto`: one plane per run; onesided needs RDMA
# with atomics). `ipoib`, `timeout` and `nodes` behave as in `just dsm`: clients
# serve on after printing LOAD-RESULT, so `timeout` is what ends them.

# Run examples/register_load: a closed loop of one register primitive against a target.
load preset backend="udp" mode="message" op="read" target="one" clients="1" ops="10000" ipoib="false" results="" timeout="320" nodes="0" extra="": \
        (_play preset "load.yaml" (
            "-e backend=" + backend
            + " -e load_mode=" + mode
            + " -e load_op=" + op
            + " -e load_target=" + target
            + " -e clients=" + clients
            + " -e ops=" + ops
            + " -e use_ipoib=" + ipoib
            + " -e results_file=" + results
            + " -e run_timeout=" + timeout
            + " -e node_count=" + nodes
            + " " + extra
        ))

# Opt-in NIC/CPU tuning A/B switch (Electrode-equivalent: coalescing off,
# single queue + every IRQ to CPU0, performance governor, MTU 3000, big
# socket buffers). NEVER part of prepare/bootstrap: the untuned state is
# the measurement baseline. `state=tuned` applies it; `state=default` (or
# `stock`, the shield recipe's word) restores the recorded defaults. Not
# persistent across reboots.

# Apply the NIC/CPU tuning (`state=tuned`) or restore the recorded defaults.
tune preset state="tuned" extra="": (_play preset "tune.yaml" ("-e nic_tuning=" + state + " " + extra))

# The boot shield: isolcpus=, nohz_full=, rcu_nocbs= for a core range through grub
# and a reboot (only when the boot line changes). Then the workqueues move off
# those cores and the RT runtime is unlimited; `cores=stock` restores all of it. The capabilities
# probe shows the state as the matrix header's `isolated cores`.
# `just shield xl170-cleanup-9 2-19 "--limit node1,node2,node3"`, `just shield vm 2-3`.

# Isolate a core range at boot through grub (`cores=stock` restores).
shield preset cores="stock" extra="": (_play preset "shield.yaml" ("-e shield_cores=" + cores + " " + extra))

# Iterate: re-sync source + rebuild (the typical dev loop).
iterate preset:
    @just deploy {{preset}}
    @just build {{preset}}

# Full setup from scratch: preflight + prepare + deploy + build + discover.
bootstrap preset:
    @just preflight {{preset}}
    @just prepare {{preset}}
    @just deploy {{preset}}
    @just build {{preset}}
    @just discover {{preset}}

# Bootstrap from a manifest in one shot: inventory, then preflight + prepare + deploy + build + discover.
# Assumes cloudlab/manifests/<preset>.manifest.xml is in place.

# Generate the inventory from the manifest, then bootstrap the cluster.
from-manifest preset:
    @just inventory {{preset}}
    @just bootstrap {{preset}}

# ---------------------------------------------------------------------------
# The first test tier: the Vagrant cluster in vm/, driven by the
# same playbooks as CloudLab through the preset `vm` of `_play`. Vagrant
# generates the SSH half of the inventory; ansible/inventories/vm.yaml holds
# cluster_ip, base_dir and build_preset.
# ---------------------------------------------------------------------------
vm_inventory := "vm/.vagrant/provisioners/ansible/inventory/vagrant_ansible_inventory"

# Bring the VM nodes up (all four by default; `just vm-up "node1 node2"` for a subset).
vm-up nodes="node1 node2 node3 node4":
    cd vm && vagrant up {{nodes}}

# Re-run the provisioning play on running nodes (after editing the vm path of ansible/commpass/prepare.yaml).
vm-provision:
    cd vm && vagrant provision

# Run one ansible/commpass playbook against the VM: `just vm-play discover.yaml`,
# `just vm-play vr.yaml "-e backend=udp -e f=1"` (the preset `vm` of `_play`).

# Run one ansible/commpass play against the VM.
vm-play playbook extra="": (_play "vm" playbook extra)

# Configure + build commpass inside the VM nodes (debug preset, in /vagrant/build).
# The shared folder is a Vagrant rsync folder kept current by `vagrant rsync-auto`,
# which does not survive a host reboot. So the recipe syncs explicitly before
# every build: the machines must never build a tree other than the one here.

# Sync the tree to the VM nodes, then build the debug preset on them.
vm-build:
    cd vm && vagrant rsync
    @just vm-play build.yaml

# The unit tests as root on VM node1 with the NIC-bound tests enabled
# (COMMPASS_TEST_IFACE=eth1): `just vm-test`, or `just vm-test "Discover.*"`.
# The filter goes through a JSON extra var: ansible splits a plain `-e k=v`
# on spaces, which would hand ctest a bare `-R`.

# Run ctest as root on VM node1 with the NIC-bound tests enabled, optionally filtered.
vm-test filter="": (_play "vm" "unit_tests.yaml" ("-e build_preset=debug -e '{\"ctest_args\": \"" + (if filter != "" { "-R " + filter } else { "" }) + "\"}'"))

# Scenario matrix on the VM: probe, then every cell the VM can run, then the tier's
# matrix file, `<baselines>/vm.md`. `just vm-matrix "vr"` runs only matching cells.

# Run the scenario matrix on the VM and write its matrix file.
vm-matrix only="": (_play "vm" "capabilities.yaml" ("-e caps_dir=" + justfile_directory() + "/.matrix/vm/caps"))
    cd cloudlab && uv run commpass-cloudlab matrix --tier vm \
        --inventory ../{{vm_inventory}} --inventory inventories/vm.yaml \
        --caps-dir ../.matrix/vm/caps --logdir ../.matrix/vm/logs \
        --out ../{{baselines}}/vm.md {{ if only != "" { "--only '" + only + "'" } else { "" } }}

# Scenario matrix on a CloudLab cluster: `just matrix xl170-cleanup-4`.
matrix preset only="": (_play preset "capabilities.yaml" ("-e caps_dir=" + justfile_directory() + "/.matrix/" + preset + "/caps"))
    cd cloudlab && uv run commpass-cloudlab matrix --tier {{preset}} \
        --inventory inventories/{{preset}}.yaml \
        --caps-dir ../.matrix/{{preset}}/caps --logdir ../.matrix/{{preset}}/logs \
        --out ../{{baselines}}/{{preset}}.md {{ if only != "" { "--only '" + only + "'" } else { "" } }}

# A milestone on a hardware tier against a before ref: clean, deploy, build, the matrix, asan
# and the comparison with the ref's committed matrix. Then the ref's tree built beside this one,
# the A/B (five rounds) with its table, and the probe cell's rounds. Every log lands under the
# workspace directory (analysis/milestone/README.md). The labels title the A/B table's columns:
# `just milestone xl170-cleanup-9 0fce70f <workspace> "the last close" "this change"`.

# Run a hardware tier's milestone against a before ref, logs under the workspace.
milestone preset before workspace old="" new="":
    analysis/milestone/milestone.sh {{preset}} {{before}} {{workspace}} "{{old}}" "{{new}}"

# Compare a tier's matrix file with an earlier one: a saved copy, or the file at a git ref
# (default HEAD~1) where the matrix files are committed. Under the default directory they are
# not, so `tier.sh` saves a copy before its run. `--rename` maps renamed cells and `--new` declares
# added ones: `just compare vm`, `just compare vm .matrix/vm/saved.md`,
# `just compare r320-cleanup-9 fc84f5a "--rename 'a [udp]=b [udp]' --new 'c [rdma]'"`.
# Exit 2 when the node states differ (--force to compare anyway).

# Compare a tier's matrix file with the one at a git ref or in a file.
compare tier ref="HEAD~1" extra="":
    @mkdir -p .matrix/{{tier}}
    @if [ -f "{{ref}}" ]; then cp "{{ref}}" .matrix/{{tier}}/before.md; else git show {{ref}}:{{baselines}}/{{tier}}.md > .matrix/{{tier}}/before.md; fi
    cd cloudlab && uv run commpass-cloudlab compare --before ../.matrix/{{tier}}/before.md --after ../{{baselines}}/{{tier}}.md {{extra}}

# The commpass series of the paper's three figures from this tree, at the paper's points
# (analysis/milestone/figures/README.md): `just figures xl170-cleanup-9 vr <workspace>`,
# `just figures xl170-cleanup-9 fd <workspace> tuned`, `just figures r320-cleanup-9 registers <workspace>`.
# The results land in <workspace>/<figure> (the detectors' in <workspace>/fd-<state>), resumable.
# `figures.py page` turns them into the page's tables.

# Run the campaign of one of the paper's figures (vr, fd, registers) into the workspace.
figures tier figure workspace state="stock":
    analysis/milestone/figures/{{figure}}.sh {{tier}} {{ if figure == "fd" { workspace + "/fd-" + state } else { workspace + "/" + figure } }} {{ if figure == "fd" { state } else { "" } }}

# ---------------------------------------------------------------------------
# Electrode NSDI'23 baseline (Ubuntu 20.04 + kernel 5.8; separate from commpass).
#
# `f` selects the replica count: replicas = first 2f+1 inventory hosts, client
# = the next host (f=1 -> 3 replicas + 1 client; f=3 -> 7 + 1). The recipes
# provision the nodes; `electrode-run` runs one experiment. NOTE: these can
# only be run against an Electrode cluster (e.g. electrode-utah-xl170-8), not
# a commpass cluster.
#
# These recipes use an OLDER ansible-core (2.16) via `uvx`, isolated from the
# project's pinned ansible. Ubuntu 20.04 only ships Python 3.8, and
# ansible-core >= 2.18 refuses Python < 3.9 on the managed node. Version 2.16 still
# supports 3.8 targets and uses the node's system Python (so the apt module's
# python3-apt works). The `limit` parameter is for testing on one node first.
# They do not go through `_play`, whose ansible is the project's.
# ---------------------------------------------------------------------------

electrode_ansible := "uvx --from 'ansible-core>=2.16,<2.17' ansible-playbook"

# Upgrade each node to mainline kernel 5.8.0 and install Electrode deps.
electrode-prepare preset limit="all":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} --limit {{limit}} electrode/prepare.yaml

# git clone the Electrode source onto every node.
electrode-fetch preset limit="all":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} --limit {{limit}} electrode/fetch.yaml

# NIC tuning + config.txt + eths[]/CLUSTER_SIZE codegen for the chosen f.
electrode-configure preset f="1":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} electrode/configure.yaml -e electrode_f={{f}}

# Build the eBPF handler + replica/client binaries for the chosen f.
# opt = the optimizations to compile in. Default = all three (the paper's
# "+Electrode" accelerated build). Pass opt="" to build the vanilla Multi-Paxos
# baseline (no eBPF offloads; run it with accelerated=false).
#
# `opt` MUST go through ansible's JSON `-e` form. The key=value parser splits
# `-e key="a b c"` on whitespace, so only the FIRST -D flag would survive
# and FAST_QUORUM_PRUNE/FAST_REPLY would be silently dropped. The eBPF then
# compiles to a 16-byte XDP_PASS stub (accelerated == broadcast-only). JSON
# extra-vars preserve the spaces.

# Build the eBPF handler and the replica and client binaries for the chosen f.
electrode-build preset f="1" opt="-DTC_BROADCAST -DFAST_QUORUM_PRUNE -DFAST_REPLY":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} electrode/build.yaml -e electrode_f={{f}} \
        -e '{"electrode_opt_flags": "{{opt}}"}'

# Full Electrode setup: prepare + fetch + configure + build.
electrode-bootstrap preset f="1":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} electrode/bootstrap.yaml -e electrode_f={{f}}

# Run one experiment: start handler+replicas, run the client (n requests),
# print its latency/throughput, then tear down. f must match the last
# electrode-configure/build (CLUSTER_SIZE is compiled in).

# Run one Electrode experiment: handler, replicas, client, results, teardown.
electrode-run preset f="1" n="100000" threads="1" accelerated="true" results="" clients="1":
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} electrode/run.yaml \
        -e electrode_f={{f}} -e electrode_n={{n}} -e electrode_threads={{threads}} \
        -e electrode_accelerated={{accelerated}} -e results_file={{results}} \
        -e electrode_clients={{clients}}

# Stop a running/crashed experiment and return the NIC to a clean state.
electrode-stop preset:
    cd ansible && ANSIBLE_INVENTORY=inventories/{{preset}}.yaml \
        {{electrode_ansible}} electrode/stop.yaml

# ---------------------------------------------------------------------------
# Local C++ build (delegates to CMake presets)
# ---------------------------------------------------------------------------

# Build the local Debug configuration.
local-debug:
    cmake --preset debug
    cmake --build --preset debug -j

# Build the local Release configuration.
local-release:
    cmake --preset release
    cmake --build --preset release -j

# Run the local C++ test suite (Debug build must exist).
test:
    ctest --preset debug --output-on-failure

# ---------------------------------------------------------------------------
# Checks: what runs on a change. `just check` is the pre-push
# hook; `just vm-check` adds the privileged tests and the VM cells a change
# names, e.g. `just vm-check "ukharon ring FD|pingpong"`.
# ---------------------------------------------------------------------------

# The lint is clang-tidy at the version the pre-push hook pins (.pre-commit-config.yaml), under the root .clang-tidy
# and the tests' three. The runner (analysis/readability/tidy.py) lints every unit of build/debug's compile database
# in parallel, and every enabled check is an error. Configure the debug preset first.

# Lint every unit of the tree with the pinned clang-tidy.
tidy:
    pre-commit run clang-tidy --hook-stage pre-push --all-files

# The workflow runs the check on Ubuntu 24.04, whose tools are older than a developer's: its clang binding, its
# compiler, its `just`. `tools/ci/` holds a container of that environment. The recipe clones HEAD inside it and runs
# every line of `just check`, whatever the others did. It needs docker. The logs land in build/ci/.

# Run `just check` on HEAD in a container of the workflow's environment.
check-ubuntu commit="HEAD":
    tools/ci/run.sh {{commit}}

# git connects to the remote before it runs a push hook, and the remote closes a connection that stays idle for the
# check's minutes. So the check runs first and the push follows without the hooks, which the check has just run.

# Run `just check`, then `git push` with the arguments given.
push *args:
    just check
    git push --no-verify {{ args }}

# The Doxyfile at the root lists every public declaration of include/. What doxygen could not resolve goes to
# build/doxygen/warnings.log, and the recipe prints that file.

# Render the API reference from the doc blocks of the public headers into build/doxygen/html.
doxygen:
    #!/usr/bin/env bash
    set -eu
    mkdir -p build/doxygen
    doxygen Doxyfile
    echo "the reference: build/doxygen/html/index.html"
    if [ -s build/doxygen/warnings.log ]; then
      echo "doxygen's warnings (build/doxygen/warnings.log):"
      cat build/doxygen/warnings.log
    fi

# Build debug, asan and release, then run the unprivileged tests under debug and asan, the docs, the hooks,
# the tooling tests, the census, the checks and `just tidy`. Release is the hardware tiers' preset:
# its fortified -O2 build rejects what -O0 lets through.

# Build debug, asan and release, then run the tests, the docs build, the hooks and every check.
check:
    cmake --preset debug && cmake --build --preset debug
    cmake --preset asan && cmake --build --preset asan
    cmake --preset release && cmake --build --preset release
    ctest --preset debug --output-on-failure
    ctest --preset asan --output-on-failure
    mkdocs build --strict
    SKIP=bit-op-check,paragraph-check pre-commit run --all-files
    just validate
    just typecheck
    uv --project cloudlab run pytest -q cloudlab/tests analysis
    python3 analysis/exceptions/census.py --check
    python3 analysis/exceptions/check_map.py
    python3 analysis/layering/check_includes.py
    python3 analysis/docs/check_paths.py
    python3 analysis/readability/check_comments.py
    python3 analysis/readability/check_paragraphs.py
    python3 analysis/readability/check_prose.py
    python3 analysis/readability/check_prose.py --report
    python3 analysis/readability/check_bit_ops.py --report
    python3 analysis/readability/check_abbreviations.py --report \
        utils mem net system discovery meta xdp backends runtime commpass \
        examples examples/protocols examples/clean tests examples/protocols/tests examples/clean/tests
    python3 -m pytest -q analysis/readability
    just tidy

# The fold's directory on the controller, where the two runs' result files land.
_fold_dir:
    @mkdir -p .matrix/vm/fold

# Fold acceptance: run one play twice on the VM with two programs, and compare the record shapes.
# The first program is the reference, the second the one that should print the same records.
# `reference`, `candidate` and `extra` are `-e` words inserted into the ansible command line as
# given (not re-quoted). A value with spaces (a flag set) must travel as a
# single-quoted JSON extra var. Ansible splits a plain `-e k=v` on spaces and the
# program would see the first word only. The shape of a call:
#   `just vm-fold-accept <play>.yaml "-e <program variable>=<reference>" "-e <program variable>=<candidate>" "<the play's other variables>"`
# The two runs' result files (the commpass_run role's) are what fold-accept compares.

# Run one play twice on the VM, once per program, and compare the record shapes.
vm-fold-accept playbook reference candidate extra="": _fold_dir \
        (_play "vm" playbook
            extra + " " + reference + " -e results_file=" + justfile_directory() + "/.matrix/vm/fold/reference.json") \
        (_play "vm" playbook
            extra + " " + candidate + " -e results_file=" + justfile_directory() + "/.matrix/vm/fold/candidate.json")
    cd cloudlab && uv run commpass-cloudlab fold-accept --reference ../.matrix/vm/fold/reference.json --candidate ../.matrix/vm/fold/candidate.json

# The matrix cells matching a regex, on the VM, written to .matrix/vm/check.md (the committed baseline is untouched).
vm-cells only: (_play "vm" "capabilities.yaml" ("-e caps_dir=" + justfile_directory() + "/.matrix/vm/caps"))
    cd cloudlab && uv run commpass-cloudlab matrix --tier vm \
        --inventory ../{{vm_inventory}} --inventory inventories/vm.yaml \
        --caps-dir ../.matrix/vm/caps --logdir ../.matrix/vm/logs \
        --out ../.matrix/vm/check.md --only '{{only}}'

# Build on the VM, run every test as root on node1 (debug and asan), then the cells a change names.
vm-check only="":
    @just vm-build
    @just vm-test
    @just vm-play build.yaml "-e build_preset=asan"
    @just vm-play unit_tests.yaml "-e build_preset=asan"
    {{ if only != "" { "just vm-cells '" + only + "'" } else { "true" } }}
