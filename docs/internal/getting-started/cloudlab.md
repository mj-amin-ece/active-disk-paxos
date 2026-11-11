# CloudLab deployment

!!! info "Source of truth"
    [`cloudlab/`](https://github.com/swystems/commpass/tree/main/cloudlab) (the profile, the presets, the Python tooling),
    [`ansible/`](https://github.com/swystems/commpass/tree/main/ansible) (the plays),
    [`justfile`](https://github.com/swystems/commpass/blob/main/justfile) (the recipes).
    [`cloudlab/README.md`](https://github.com/swystems/commpass/blob/main/cloudlab/README.md)
    and [`ansible/README.md`](https://github.com/swystems/commpass/blob/main/ansible/README.md) hold the detail.

## When to use this vs the Vagrant test VM

| Environment | Use it for | Hardware |
|---|---|---|
| [Test VM](test-vm.md) | Day-to-day development and the privileged tests. | Four VMs on one host: virtio NICs, RDMA through Soft-RoCE. |
| CloudLab | What the VM cannot run, and every measurement. | The node types the presets name, from ConnectX-3 InfiniBand to BlueField DPUs. |

The VM cannot run AF_XDP zero-copy, a hardware multicast group or native InfiniBand.

## End-to-end flow

```
choose a preset  ->  instantiate on the portal  ->  save the manifest
                                                          |
                                                    just inventory
                                                          |
                    just bootstrap   (preflight, prepare, deploy, build, discover)
                                                          |
                          just pingpong    just vr    just dsm    ...
```

The recipes need `just` and `uv`.
`just setup` installs the Python tooling once, under `cloudlab/.venv/`.

1. **Choose a preset.** A preset is a JSON file that names a cluster shape: the hardware, the node count, the image and the branch.
   [Presets](presets.md) lists every one.
   The shapes for development are under [`cloudlab/presets/`](https://github.com/swystems/commpass/tree/main/cloudlab/presets).
   The campaigns of the paper and the thesis are under `cloudlab/presets/campaigns/`, kept as they were run.
   `just validate` checks every preset against the model in `cloudlab/tools/models.py`.

2. **Instantiate the experiment** on the CloudLab portal, with the profile
   [`cloudlab/profile.py`](https://github.com/swystems/commpass/blob/main/cloudlab/profile.py)
   and the values from the preset's `params` block.
   With `auto_bootstrap: true` each node provisions and builds itself at first boot.
   It runs `ansible/commpass/prepare.yaml` and `ansible/commpass/bootstrap.yaml` locally.
   With `false`, the default, you drive the cluster from your machine with the recipes below.

3. **Save the manifest.** Copy the manifest XML from the "Manifest" tab of the experiment to `cloudlab/manifests/<preset>.manifest.xml`.

4. **Generate the inventory.** `just inventory <preset>` reads the preset and the manifest and writes `ansible/inventories/<preset>.yaml`.

5. **Drive the cluster** with the recipes:

      ```sh
      just bootstrap <preset>       # preflight + prepare + deploy + build + discover
      just iterate <preset>         # deploy + build: the loop while changing code
      just from-manifest <preset>   # inventory + bootstrap

      just preflight <preset>       # check the experiment-LAN link of every node and the ping mesh
      just prepare <preset>         # install the toolchain and the libraries on every node
      just deploy <preset>          # rsync the local tree to every node
      just build <preset>           # configure and build with the CMake preset of the inventory
      just discover <preset>        # run examples/discover on every node, as a smoke test
      just rdma <preset>            # bring up IPoIB and run discover over the InfiniBand port (r320)
      just pingpong <preset>        # run examples/pingpong between the first two nodes
      just dsm <preset>             # run examples/abd, the register benchmark, on every node
      ```

      From `preflight` down, each recipe runs one play of `ansible/commpass/` against the inventory of the preset.
      A play finds the interface of a node by the `cluster_ip` it bears.
      CloudLab does not rename the interfaces to the names in the manifest.

## Quick reference

```sh
just setup                                        # once: install the Python tooling under cloudlab/.venv
just validate                                     # check every preset against the model
just inventory basic-apt-r320-3                   # write the inventory from the saved manifest
just bootstrap basic-apt-r320-3                   # preflight, prepare, deploy, build, discover
just dsm basic-apt-r320-3 udp message 1 1 2000    # a register run: backend mode writers readers ops
```

[`cloudlab/README.md`](https://github.com/swystems/commpass/blob/main/cloudlab/README.md)
is the full walkthrough: uploading the profile, adding a preset or a hardware class, the scenario matrix.
[`ansible/README.md`](https://github.com/swystems/commpass/blob/main/ansible/README.md)
describes every play and its variables.
[Registers → Benchmark](../programming-model/registers.md#benchmark) explains the register run.

## Electrode NSDI'23 baseline

[Electrode](https://github.com/Electrode-NSDI23/Electrode) is the Multi-Paxos and VR system on eBPF from NSDI'23.
The repository provisions it as a comparison point for the replication benchmark.
It is not a commpass cluster: its eBPF code is pinned to Ubuntu 20.04 with the mainline kernel 5.8.
Use the `electrode-utah-xl170-8` preset: eight xl170 nodes, for seven replicas and one client.

```sh
just electrode-bootstrap electrode-utah-xl170-8 1   # prepare + fetch + configure + build, for f=1
just electrode-run       electrode-utah-xl170-8 1   # one experiment: the replicas, the client, the results
just electrode-stop      electrode-utah-xl170-8     # stop the experiment and clean the NIC
```

`f` is the second positional argument and sets the replica count.
The replicas are the first `2f+1` hosts of the inventory, and the client is the next one.
`f` must be the same for `electrode-configure`, `electrode-build` and `electrode-run`, because Electrode compiles the cluster size in.

The plays are under `ansible/electrode/` and run under `ansible-core` 2.16.
Ubuntu 20.04 ships Python 3.8, which `ansible-core` 2.18 and later refuse on a managed node.
The NIC tuning is the `nic_tuning` role the commpass plays use, so the two systems are tuned alike.
[`ansible/README.md`](https://github.com/swystems/commpass/blob/main/ansible/README.md#electrode-nsdi23-baseline)
lists every recipe and the commands to run by hand.

## DM-ABD baseline (SWARM, SOSP'24)

DM-ABD is the ABD register of the paper
[SWARM: Replicating Shared Disaggregated-Memory Data in No Time](https://dl.acm.org/doi/10.1145/3694715.3695945).
For a value larger than 8 bytes it runs three operations in parallel, which the paper calls In-n-Out.
They are an out-of-place write of the value, a compare-and-swap of the timestamp and an in-place write of the value.
It is the comparison point for the registers, as Electrode is for the replication benchmark.

It is not a commpass cluster either.
It runs from its own repository, [swystems/swarm-artifacts](https://github.com/swystems/swarm-artifacts).
That repository is a patched copy of the SWARM artifact that runs on CloudLab `r320` machines under Ubuntu 24.04.
Its `run_cloudlab.md` holds what reproduces the paper's results, and a benchmark made for the comparison with commpass.
The steps below are that repository's own, copied here. Nothing in this tree checks them.

The commpass side of the comparison is `just abd-ycsb`, which runs the register benchmark in the same process layout
([`ansible/README.md`](https://github.com/swystems/commpass/blob/main/ansible/README.md)).

**The cluster.** Instantiate the profile <https://www.cloudlab.us/p/xdp-bypass23/swarm-cluster-test> with 19 nodes.

**The repository.** You need write access to `/opt` on the nodes:

```sh
cd /opt
git clone https://github.com/swystems/swarm-artifacts.git
cd swarm-artifacts
```

Every step assumes `/opt/swarm-artifacts` as the base directory.

**SSH names for the nodes.** `scripts/config.sh` names the nodes and expects SSH access to them without a password:

1. When the experiment has started, save its XML manifest as `./manifest.xml`.
2. Run `python3 manifest_to_ssh_config.py --manifest manifest.xml > cloudlab_ssh`.
   Check the user it wrote, or name one with `--user`.
3. Add the line `Include <absolute path of the repository>/cloudlab_ssh` at the top of `~/.ssh/config`.

**The configuration.** Replace the contents of `scripts/config.sh` with:

```sh
# Use the absolute path
ROOT_DIR="/opt/swarm-artifacts"
BIN_DIR="${ROOT_DIR}"/bin
LOG_DIR="${ROOT_DIR}"/logs
WORKLOAD_DIR="${ROOT_DIR}"/workloads
YCSB_BIN="${ROOT_DIR}"/YCSB/bin/ycsb.sh

TMUX_SESSION=oops

FIRST_MACHINE=1
FIRST_SERVER=$FIRST_MACHINE
SERVER_MACHINES=3
FIRST_CLIENT=$(($FIRST_MACHINE + $SERVER_MACHINES))
CLIENT_MACHINES=16
MACHINE_COUNT=$(($SERVER_MACHINES + $CLIENT_MACHINES))
REGISTRY_MACHINE=machine$FIRST_MACHINE

# Set ssh names of the machines. Should be the same for the gateway and for
# the servers/clients
for i in $(seq 1 30); do
  declare "machine${i}=node${i}"
done

# Set fqdn names of the machines (use `hostname -f`)

for i in $(seq 1 30); do
  declare "machine${i}hostname=$(eval echo \${machine${i}})"
done

# Memcached does not run with root access
#PONY_HAVE_SUDO_ACCESS=false
#PONY_SUDO_ASKS_PASS=false
#PONY_SUDO_PASS="MyPass"

# Do not edit below this line
machine2ssh () {
    local m=$1
    echo "${!m}"
}

machine2hostname () {
    local m=$1
    local m_hn=${m}hostname
    echo "${!m_hn}"
}

export DORY_REGISTRY_IP=$(machine2hostname $REGISTRY_MACHINE)
```

**The run.**

```sh
./clear-logs.sh                                      # when earlier experiments were run
./chown-all.sh <your_cloudlab_user> /opt/swarm-artifacts
update-scripts.sh                                    # deploys config.sh and workloads/
experiments/commpass_dmabd.sh
```

The run takes several minutes. When it has finished, collect the results into `logs/commpass/`:

```sh
./gather-logs.sh
```

`run_cloudlab.md` and `README.md` of that repository help when a step fails.

## Useful caveats

- An r320 node has a ConnectX-3 VPI card: port 1 is InfiniBand and port 2 is Ethernet.
  The cluster LAN sits on port 2, where RDMA runs as RoCE.
  `just rdma <preset>` brings up IPoIB on port 1 and runs discover over the InfiniBand plane.
- The registry prefers RDMA, and the RDMA backend refuses the kernel-side routines.
  A run that needs them names UDP or AF_XDP as its backend.
- The manifests and the generated inventories are ignored by git, because they carry the host names and the login of one experiment.
  `just inventory <preset>` writes an inventory again from its manifest.
- `uv` manages the Python tooling in `cloudlab/.venv/`, and `cloudlab/uv.lock` is committed.
  Run `just setup` again after a change of `cloudlab/pyproject.toml`.
