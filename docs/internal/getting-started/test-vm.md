# Test VM environment

!!! info "Source of truth"
    [`vm/Vagrantfile`](https://github.com/swystems/commpass/blob/main/vm/Vagrantfile),
    [`ansible/commpass/prepare.yaml`](https://github.com/swystems/commpass/blob/main/ansible/commpass/prepare.yaml)
    (the provisioning play, run with `vm: true`).

Several examples need a multi-node Linux cluster, among them `receive`, `ack_kernel`, `quorum_kernel`, `pingpong` and `passive`.
The repo ships a Vagrant and Ansible setup under [`vm/`](https://github.com/swystems/commpass/tree/main/vm).
It brings up four Ubuntu 24.04 VMs with the toolchain and the dependencies installed.

## Prerequisites on the host

- [Vagrant](https://www.vagrantup.com/) with the `libvirt` provider, the only provider the `Vagrantfile` configures.
- [Ansible](https://www.ansible.com/) on the host, used by the `ansible` provisioner.
- Disk space for the `bento/ubuntu-24.04` box, the disks of four VMs and the build artefacts.

A libvirt that ships its modular daemons needs their sockets enabled, not the monolithic `libvirtd` alone.
`vagrant-libvirt` opens the daemons in turn and stops at the first socket it cannot reach:

```sh
sudo systemctl enable --now virtqemud.socket virtnetworkd.socket virtstoraged.socket \
  virtnodedevd.socket virtsecretd.socket virtnwfilterd.socket
```

After an upgrade of Vagrant itself, `vagrant plugin expunge --reinstall` rebuilds the provider plugin.

## Topology

| Node    | IP            | Provider CPUs | Memory  | Box                  |
|---------|---------------|---------------|---------|----------------------|
| `node1` | `10.10.0.10`  | 4             | 2048 MB | `bento/ubuntu-24.04` |
| `node2` | `10.10.0.11`  | 4             | 2048 MB | `bento/ubuntu-24.04` |
| `node3` | `10.10.0.12`  | 4             | 2048 MB | `bento/ubuntu-24.04` |
| `node4` | `10.10.0.13`  | 4             | 2048 MB | `bento/ubuntu-24.04` |

All four nodes share a Vagrant `private_network`.
The `Vagrantfile` defines them in one loop over a name-to-IP table.
The repo root is synced into `/vagrant` on each guest through rsync, with `build/` excluded.
One `vagrant rsync-auto` watcher runs in the background for the whole cluster.
An example for two or three nodes uses a subset of the four: `vagrant up node1 node2` brings up only those.

The examples take the peers on the command line as `name=ip` words.
On the VM pass `node1=10.10.0.10 node2=10.10.0.11` and so on, as the plays do.

## Bring it up

From the repo root:

```sh
cd vm
vagrant up                    # provisions all four nodes; first run is slow
vagrant up node1 node2        # …or just bring up the subset you need
```

The `ansible` provisioner runs `ansible/commpass/prepare.yaml`, the same play that provisions a CloudLab cluster.
With `vm: true` the play keeps the box kernel and adds Soft-RoCE, where the CloudLab path installs the HWE kernel.
It installs every package from the Ubuntu archives through apt:

- The toolchain: `build-essential`, `g++-13`, `cmake`, `ninja-build`, `mold`, `clang`, `git`, `pkg-config`, `gcc-multilib` and `rsync`.
- The commpass dependencies: `libfmt-dev`, `libxdp-dev`, `libbpf-dev`, `libcgroup-dev`, `libibverbs-dev`, `liburing-dev` and `librdmacm-dev`.
- The RDMA userspace stack: `rdma-core`, `ibverbs-utils`, `rdmacm-utils`, `infiniband-diags` and `perftest`.
- On the VM only, `linux-modules-extra` for the running kernel, which holds `rdma_rxe`.

The play also does the following:

- It adds `/usr/local/lib` and `/usr/local/lib64` to the search path of the dynamic linker and refreshes `ldconfig`.
- It sets the hostname of each node to its inventory name.
- It writes every peer whose cluster address the inventory defines into `/etc/hosts`.
- On the VM it installs the two boot services described under [Limitations](#limitations).

The play refuses an Ubuntu older than 24.04.
It adds no third-party apt repository and builds nothing from source.

## Build inside the VM

```sh
vagrant ssh node1
cd /vagrant
./build_debug.sh
```

The repo is synced from the host with rsync.
`vagrant up` starts a `vagrant rsync-auto` watcher that mirrors changes into `/vagrant` on each node.
That watcher does not survive a host reboot, and a stale `/vagrant` builds and tests without a warning.
For that reason `just vm-build` runs `vagrant rsync` itself before the build play.
Run it, or `cd vm && vagrant rsync`, after any pause of the host.

## Run a multi-node example

In two terminals (one per node):

```sh
# Terminal 1
vagrant ssh node1 -c 'cd /vagrant && ./build/debug/examples/discover eth1 node1=10.10.0.10 node2=10.10.0.11'

# Terminal 2
vagrant ssh node2 -c 'cd /vagrant && ./build/debug/examples/discover eth1 node1=10.10.0.10 node2=10.10.0.11'
```

`eth1` is the private-network interface on the nodes.
Run `ip link` to check the name if yours differs.

## Driving the VM with the playbooks

The playbooks under `ansible/commpass/` run against the VM as they do against CloudLab.
Vagrant generates the SSH half of the inventory on `vagrant up`.
`ansible/inventories/vm.yaml` holds the cluster IPs, `base_dir: /vagrant`, `cluster_interface: eth1` and `build_preset: debug`.
From the repository root:

```sh
just vm-up                     # all four nodes (or: just vm-up "node1 node2")
just vm-build                  # vagrant rsync, then the build play (debug preset) on every node
just vm-play discover.yaml     # any playbook; extra vars as the second argument:
just vm-play vr.yaml "-e backend=udp -e f=1 -e requests=2000"
just vm-provision              # re-run the provisioning play on running nodes
just vm-test                   # ctest as root on node1 (or: just vm-test "Discover.*")
just vm-matrix                 # the scenario matrix on the VM (or: just vm-matrix "vr")
just vm-cells "<regex>"        # the matching cells alone, to .matrix/vm/check.md
just vm-check "<cells>"        # the per-change gate: every test as root (debug, asan) plus the named cells
just vm-fold-accept ukharon.yaml "<reference>" "<candidate>"   # the play once per program, the record lines of the two runs compared
```

A recipe that runs a play stops with a message when the inventory Vagrant generates is missing.

`just vm-fold-accept <playbook> <reference> <candidate> [extra]` checks that one program prints the record lines of another.
It is the test a program must pass before it replaces another one.
The recipe runs the play twice on the VM.
`reference` and `candidate` are the `-e` words that select the program of each run, and `extra` holds the words both runs share.
A value with spaces must travel as a single-quoted JSON extra var, because Ansible splits a plain `-e key=value` on spaces.
For the flags of `ukharon.yaml` that word is `-e '{"fd_flags": "--topology ring --plane send --detect deadline"}'`.
Inside the double quotes of the recipe argument, each `"` of the JSON takes a backslash.
The runs write their result files to `.matrix/vm/fold/reference.json` and `.matrix/vm/fold/candidate.json`.
`commpass-cloudlab fold-accept` then compares the two files over the whole run, in three things:

- the shape of each record line, which is its prefix and its ordered keys;
- the record families present;
- the `variant=` token of the `FD-CONFIG`, `FD-GAP-HIST` and `FD-FP-SUMMARY` records.

It prints every difference and exits non-zero when it finds one.
The set of hosts must match too.
Values, counts and the lines that are not records are not compared, because they vary from run to run.

## Tear down

```sh
cd vm
vagrant halt          # power off; box disks remain
vagrant destroy -f    # remove VMs entirely
```

## Limitations

- **RDMA is Soft-RoCE.**
  The provisioning play loads `rdma_rxe` and installs `rxe-link.service`, which creates `rxe0` on `eth1` at boot.
  The RDMA backend, the one-sided register plane and the atomics therefore run in the VM.
  A software RDMA device has no hardware multicast group.
  Check the device with `vagrant ssh node1 -c 'rdma link show'`.
- **One RX queue on `eth1`.**
  The `Vagrantfile` gives the interface four virtio queues, and virtio has no flow steering.
  The provisioning play installs `afxdp-queues.service`, which reduces `eth1` to one combined queue at boot.
  Without steering the AF_XDP queue set is every queue, so on four queues the backend would bind four sockets.
  Check with `vagrant ssh node1 -c 'ethtool -l eth1'`.
- **ThreadSanitizer needs ASLR off.**
  The build play and the unit-test play run the `tsan` preset under `setarch -R`.
  Without it ThreadSanitizer aborts at start-up with "unexpected memory mapping".
- **Host resources.**
  Four nodes claim 16 vCPUs and 8 GB of RAM: `libvirt.cpus = 4` and `libvirt.memory = 2048` per node.
  Lower those two lines in the `Vagrantfile`, or bring up fewer nodes, if the host cannot spare that.

## Cross-references

- Per-example invocations: [Examples](../examples.md).
- Install steps for the host, by distribution and without VMs: [Installation](installation.md).

## When a node cannot reach GitHub {#the-nodes-have-no-outbound-network}

The tests fetch googletest at configure time, from a URL in `tests/CMakeLists.txt`.
A node that cannot reach that URL cannot configure a clean build directory.
`just vm-build` keeps the build directories of the nodes, so sources fetched once stay.
After a build directory is removed on such a node, ship the fetched sources of the controller.
Then name them in the cache of each preset before rebuilding:

```sh
for n in node1 node2 node3 node4; do
  rsync -az -e "ssh -F <vagrant ssh-config>" build/debug/_deps/googletest-src/ $n:/vagrant/build/gtest-src/
done
# on each node, for debug, asan and tsan (by value: a cache left by a failed
# configure holds the variable empty, and `cmake --preset` keeps what is set):
cd /vagrant && cmake --preset <preset> -DFETCHCONTENT_SOURCE_DIR_GOOGLETEST=/vagrant/build/gtest-src
```

## The boot shield on the VM

`just shield vm 2-3` runs the boot shield play, `ansible/commpass/shield.yaml`, on the four guests.
The play sets `isolcpus=`, `nohz_full=` and `rcu_nocbs=` for cores 2-3 through grub and reboots the guests.
It then moves the workqueues off those cores.
The capabilities probe reports the isolated cores, which the matrix header shows in its `isolated cores` column.
`just shield vm stock` restores the boot line.
The play puts its words at the start of the boot line, because grub reads a `;` in the line as its end.
