# pyright: reportMissingImports=false, reportUnknownMemberType=false, reportUnknownVariableType=false
#
# CloudLab's GENI Procedure runner is Python 2: keep this file pure ASCII.
# Non-ASCII characters (em-dashes, ellipses, smart quotes, ...) break in
# two places. One is Python 2's parser without a coding declaration.
# The other is lxml's XML serializer when CloudLab lifts the docstring
# into the <tour> element. The encoding declaration above is defence in depth.
#
# The pyright pragma silences `geni.*` warnings: those modules only
# exist inside the Python-2 runner, not as local pip packages. Type
# stubs live under cloudlab/typings/.

"""Parameterized CloudLab profile for **commpass**."""

import geni.portal as portal
import geni.rspec.pg as pg

# ---------------------------------------------------------------------------
# Parameters (rendered as a form on the CloudLab portal)
# ---------------------------------------------------------------------------

pc = portal.Context()

pc.defineParameter(
    "node_count",
    "Number of nodes",
    portal.ParameterType.INTEGER,
    3,
    longDescription="Cluster size (2..32). Every node sits on a shared "
    "experimental LAN with sequential 10.10.X.<i+1>/24 IPs.",
)

pc.defineParameter(
    "hardware",
    "Hardware class",
    portal.ParameterType.STRING,
    "r320",
    # Only classes verified to carry a Mellanox NIC, against
    # https://www.cloudlab.us/portal-hardware.php. commpass's RDMA backend
    # needs one; AF_XDP needs mlx5 for zero-copy. To use a non-Mellanox
    # class, edit this profile.
    legalValues=[
        ("r320", "APT r320 -- 16 threads, 16 GB, ConnectX-3 + shared 56 Gbps IB fabric. The IB-native option."),
        ("xl170", "Utah xl170 -- 20 threads, 64 GB, Mellanox ConnectX-4 Lx 25 GbE. AF_XDP sweet spot."),
        ("c6525-25g", "Utah c6525-25g -- AMD EPYC 7302P 32 threads, 128 GB, Mellanox ConnectX-5 25 GbE."),
        ("c6525-100g", "Utah c6525-100g -- AMD EPYC 7402P 48 threads, 128 GB, ConnectX-5 + ConnectX-5 Ex 25/100 GbE."),
        (
            "r6525",
            "Clemson r6525 -- AMD EPYC 7543 128 threads, 256 GB, Mellanox ConnectX-5 100 GbE. Peak-throughput consensus.",
        ),
        (
            "r6615",
            "Clemson r6615 -- AMD EPYC 9354P 64 threads, 192 GB, Mellanox ConnectX-6 100 GbE. Newest Clemson, abundant.",
        ),
        ("sm220u", "Wisc sm220u -- Intel Xeon Silver 4314 64 threads, 256 GB, Mellanox ConnectX-6 Dx 100 GbE."),
        ("d7525", "Wisc d7525 -- AMD EPYC 7302 64 threads, 128 GB, Mellanox ConnectX-6 200 GbE. Top line rate."),
        (
            "r7525",
            "Clemson r7525 -- AMD EPYC 7542 128 threads, 512 GB, ConnectX-5 + BlueField-2 ConnectX-6 Dx. Reachable DPU.",
        ),
        (
            "d760-hgpu",
            "Powder d760-hgpu -- Intel Xeon Gold 6548N 128 threads, 512 GB, BlueField-3 ConnectX-7 + H100 NVL GPU. Scarce.",
        ),
    ],
    longDescription="Pick a class your account can instantiate on the chosen "
    "cluster. Custom images (like swarm-kv-24.04) are usually "
    "bound to a specific cluster -- match the OS image accordingly.",
)

pc.defineParameter(
    "os_image",
    "Disk image URN",
    portal.ParameterType.STRING,
    "urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU24-64-STD",
    legalValues=[
        (
            "urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU24-64-STD",
            "Stock Ubuntu 24.04 (universal; Ansible prepare.yaml installs deps) -- the default",
        ),
        (
            "urn:publicid:IDN+apt.emulab.net+image+xdp-bypass23-PG0//swarm-kv-24.04",
            "swarm-kv-24.04 (Ubuntu 24.04, kernel-bypass libs pre-installed; APT cluster only)",
        ),
        (
            "urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU22-64-STD",
            "Stock Ubuntu 22.04 (universal; Ansible prepare.yaml installs deps)",
        ),
        (
            "urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU20-64-STD",
            "Stock Ubuntu 20.04 (kernel 5.4; for the Electrode NSDI'23 baseline, which then upgrades to mainline 5.8). NOT for commpass itself -- g++-13 is unavailable on 20.04.",
        ),
    ],
    longDescription="The swarm-kv image saves ~5 min of apt-installs at boot, "
    "but is APT-cluster-specific. Use a stock Ubuntu URN on "
    "Wisconsin / Clemson / Utah.",
)

pc.defineParameter(
    "link_speed_kbps",
    "Experimental LAN bandwidth (kbps; 0 = cluster default)",
    portal.ParameterType.INTEGER,
    0,
    longDescription="1000000 = 1 Gbps, 10000000 = 10 Gbps, 25000000 = 25 Gbps. "
    "0 leaves whatever the cluster wires up by default.",
)

pc.defineParameter(
    "experiment_subnet_octet",
    "Third octet of experimental /24 (10.10.X.0/24)",
    portal.ParameterType.INTEGER,
    1,
    longDescription="Lets you run two commpass experiments on the same cluster "
    "concurrently (e.g. octet=1 for the dev cluster, octet=2 "
    "for a perf cluster) without IP collisions.",
)

pc.defineParameter(
    "auto_bootstrap",
    "Run Ansible bootstrap on instantiation",
    portal.ParameterType.BOOLEAN,
    False,
    longDescription="When true, each node's startup script clones commpass "
    "and runs ansible/commpass/prepare.yaml + ansible/commpass/bootstrap.yaml "
    "(install deps, clone, build). For artifact-evaluation "
    "or one-click reviewer setup. When false (default, for "
    "dev), you drive Ansible from your laptop after "
    "instantiation.",
)

pc.defineParameter(
    "commpass_repo",
    "commpass git repository URL",
    portal.ParameterType.STRING,
    "https://github.com/swystems/commpass.git",
    longDescription="Only used when auto_bootstrap is true.",
)

pc.defineParameter(
    "commpass_branch",
    "commpass git branch / tag",
    portal.ParameterType.STRING,
    "dev",
    longDescription="Only used when auto_bootstrap is true.",
)

params = pc.bindParameters()

if params.node_count < 2 or params.node_count > 32:
    pc.reportError(portal.ParameterError("node_count must be between 2 and 32", ["node_count"]))
pc.verifyParameters()

# ---------------------------------------------------------------------------
# Topology
# ---------------------------------------------------------------------------

request = pc.makeRequestRSpec()

lan = request.LAN("experimental-lan")
if params.link_speed_kbps > 0:
    lan.bandwidth = params.link_speed_kbps

for i in range(params.node_count):
    name = f"node{i + 1}"
    node = request.RawPC(name)
    node.hardware_type = params.hardware
    node.disk_image = params.os_image

    iface = node.addInterface("if-experimental")
    ip = f"10.10.{params.experiment_subnet_octet}.{i + 1}"
    iface.addAddress(pg.IPv4Address(ip, "255.255.255.0"))
    lan.addInterface(iface)

    if params.auto_bootstrap:
        # /local is CloudLab's per-node fast-disk mountpoint, world-writable
        # after the chmod. We clone there and run the playbooks locally.
        cmd = (
            "set -ex; "
            "export DEBIAN_FRONTEND=noninteractive; "
            "apt-get update; "
            "apt-get install -y ansible git rsync; "
            "mkdir -p /local; chmod 0777 /local; "
            "rm -rf /local/commpass; "
            f"git clone --depth 1 --branch {params.commpass_branch} {params.commpass_repo} /local/commpass; "
            "chmod -R a+rwX /local/commpass; "
            "cd /local/commpass/ansible; "
            "ansible-playbook -i 'localhost,' -c local "
            "  -e base_dir=/local/commpass "
            "  -e cluster_interface=if-experimental "
            "  -e build_preset=release "
            f"  -e commpass_repo={params.commpass_repo} "
            f"  -e commpass_branch={params.commpass_branch} "
            "  commpass/prepare.yaml commpass/bootstrap.yaml"
        )
        node.addService(pg.Execute(shell="bash", command=cmd))

pc.printRequestRSpec(request)
