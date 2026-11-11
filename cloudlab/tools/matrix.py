"""The scenario matrix: which multi-node scenarios pass on a tier, before and after any change.

A Cell is one playbook run with fixed variables on one backend.

- `plan()` decides which cells a tier can run at all, from the per-host capability probe (capabilities.yaml) and the
  host count.
- `run_cell()` runs one as an ansible-playbook subprocess with a timeout.
- `render()` writes the Markdown of a tier's matrix file, with the variables every cell ran with.

Every cell ends in exactly one of pass, fail, warn, unsupported.
A warn is an informational cell that failed: it never fails the run.
No cell of the table is informational: every cell is a gate.

Per-hardware overrides (a cell's `overrides`) are keyed on the preset's
`params.hardware` (`tier_hardware()`), never on a preset name: an override
for the r320 applies to an r320 tier of any name.

A missing capability probe makes EVERY cell of that host unsupported, not
only the hardware-dependent ones. A host the probe could not reach is a host
the matrix must not trust to run anything.

The probe also records the node state: RX queues, the tuning play's last state, the tuning facts.
`render()` prints it.
A cell may declare the tune-state class it needs (`needs_state`; `tune_class()` folds `default` into `stock`).
`tools/compare.py` refuses to compare two matrices whose states differ.
"""

from __future__ import annotations

import contextlib
import datetime as dt
import json
import re
import subprocess
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

CAP_RDMA = "rdma"
# An RDMA device that is a NIC, not software (soft-RoCE `rxe*`, soft-iWARP `siw*`).
# Soft-RoCE keeps serving one-sided reads for a killed process while requests keep flowing.
# So a cell that kills a peer needs hardware.
CAP_RDMA_HW = "rdma-hw"
CAP_IPOIB = "ipoib"  # an IPoIB netdev on the host: the native InfiniBand plane's cells
# liburing on the host and a kernel that allows io_uring: the io_uring example backend's cell
CAP_IO_URING = "io_uring"
SOFT_RDMA_PREFIXES = ("rxe", "siw")
BACKENDS = ("udp", "afxdp", "rdma")
PRESETS_DIR = Path(__file__).resolve().parents[1] / "presets"


@dataclass(frozen=True)
class Cell:
    scenario: str
    backend: str  # udp | afxdp | rdma | auto | -
    playbook: str  # file name under ansible/commpass/
    extra_vars: dict[str, str]
    needs: frozenset[str]  # capabilities every participant must have
    hosts: int  # participants: the minimum inventory size, and node_count where the play takes one
    vm_only: bool = False  # runs on the VM only, for vm_only_reason
    vm_only_reason: str = "compiled-in VM peer list"
    timeout_s: int = 600
    overrides: dict[str, dict[str, str]] = field(default_factory=dict)  # per hardware (preset params.hardware)
    informational: bool = (
        False  # a failure is reported as 'warn' and never fails the run (no cell of the table is: every cell is a gate)
    )
    needs_state: str | None = None  # stock | tuned: the tune-state class every participant must be in, None for any

    def key(self) -> str:
        return f"{self.scenario} [{self.backend}]"


@dataclass(frozen=True)
class HostCaps:
    name: str
    iface: str
    rdma_devices: tuple[str, ...]
    driver: str
    kernel: str
    rx_queues: int = 0  # the NIC's RX queue count at probe time (0: no channel information, or an old probe)
    tune_state: str = "unknown"  # what the tuning play last applied: stock | tuned | default | unknown
    ipoib: bool = False  # an IPoIB netdev exists on the host (up or down: the play brings it up)
    io_uring: bool = False  # liburing installed and io_uring allowed by the kernel (the example backend's cell)
    isolated_cores: str = (
        ""  # the boot-isolated cores (/sys/devices/system/cpu/isolated: the shield play's range, or isolcpus=)
    )
    tuning: dict[str, str] = field(
        default_factory=dict
    )  # the tuning facts the probe records: mtu, governor, adaptive_rx/tx, rx_usecs/frames, rmem_default, netdev_max_backlog (empty for an old probe)

    @property
    def has_rdma(self) -> bool:
        return bool(self.rdma_devices)

    @property
    def has_rdma_hw(self) -> bool:
        return bool(self.rdma_devices) and not any(d.startswith(SOFT_RDMA_PREFIXES) for d in self.rdma_devices)

    def soft_rdma_device(self) -> str | None:
        return next((d for d in self.rdma_devices if d.startswith(SOFT_RDMA_PREFIXES)), None)


def tune_class(state: str) -> str:
    """`default` is the recorded stock state put back: for a comparison it is `stock`."""
    return "stock" if state in ("stock", "default") else state


@dataclass
class Verdict:
    cell: Cell
    status: str  # pass | fail | warn | unsupported
    reason: str
    log: Path | None
    selected_backend: str | None
    variables: dict[str, str] = field(default_factory=dict)  # what the play was actually run with
    results: Path | None = None  # the run's result file: beside the log, for the plays on the commpass_run role


# The native InfiniBand plane is its own pair of cells over IPoIB: the port follows the netdev.
# So the register cells run over the cluster LAN on every tier, and no cell carries a per-hardware override for it.
IPOIB_PLANE = {"use_ipoib": "true"}


def cells() -> list[Cell]:
    """The table. Order is the order of the report."""
    out: list[Cell] = [
        Cell("unit tests (ctest as root)", "-", "unit_tests.yaml", {}, frozenset(), hosts=1, timeout_s=1200),
        Cell(
            "unit tests (asan)",
            "-",
            "unit_tests.yaml",
            {"build_preset": "asan", "build_first": "true"},
            frozenset(),
            hosts=1,
            timeout_s=3600,
            vm_only=True,
            vm_only_reason="sanitizer build on the VM only",
        ),
        Cell(
            "unit tests (tsan)",
            "-",
            "unit_tests.yaml",
            {"build_preset": "tsan", "build_first": "true"},
            frozenset(),
            hosts=1,
            timeout_s=3600,
            vm_only=True,
            vm_only_reason="sanitizer build on the VM only",
        ),
        Cell("discover", "auto", "discover.yaml", {}, frozenset(), hosts=2),
        Cell("pingpong", "auto", "pingpong.yaml", {"iterations": "1000"}, frozenset(), hosts=2),
        Cell(
            "pingpong verify, window 64",
            "afxdp",
            "pingpong.yaml",
            {"iterations": "20000", "backend": "afxdp", "verify": "true", "window": "64", "pin_core": "last"},
            frozenset(),
            hosts=2,
        ),
        Cell(
            "pingpong verify",
            "udp",
            "pingpong.yaml",
            {"iterations": "2000", "backend": "udp", "verify": "true", "window": "8"},
            frozenset(),
            hosts=2,
        ),
        Cell(
            "pingpong verify",
            "rdma",
            "pingpong.yaml",
            {"iterations": "2000", "backend": "rdma", "verify": "true", "window": "8"},
            frozenset({CAP_RDMA}),
            hosts=2,
        ),
        # The io_uring example backend: the plug-in built from the installed headers, registered by the program.
        # Its cell is the ping-pong where the probe found liburing and a kernel that allows io_uring.
        Cell(
            "pingpong",
            "io_uring",
            "pingpong.yaml",
            {"iterations": "1000", "backend": "io_uring"},
            frozenset({CAP_IO_URING}),
            hosts=2,
        ),
        # Two instances in one process: pingpong hosts both parties over the loopback of one host.
        # UDP needs no capability, so every tier runs it. Verified echoes, exit code as the two-host cells.
        Cell(
            "pingpong verify, two instances in one process",
            "udp",
            "single.yaml",
            {
                "example": "pingpong",
                "args": "lo 2000 --backend udp --verify --window 8 --pair",
                "run_s": "120",
                "expect": "^Avg round-trip:",
            },
            frozenset(),
            hosts=1,
        ),
        Cell(
            "receive: send, receive, quorum",
            "auto",
            "demo.yaml",
            {"example": "receive", "node_count": "3", "expect": "^Received packet with a="},
            frozenset(),
            hosts=3,
        ),
        Cell(
            "ack_kernel: kernel-side ack",
            "afxdp",
            "demo.yaml",
            {"example": "ack_kernel", "node_count": "2", "expect": "^Received packet: 2 100", "expect_host_index": "1"},
            frozenset(),
            hosts=2,
        ),
        Cell(
            "quorum_kernel: kernel-side quorum",
            "afxdp",
            "demo.yaml",
            {"example": "quorum_kernel", "node_count": "4", "expect": "^Received packet: 2 100"},
            frozenset(),
            hosts=4,
        ),
        Cell(
            "cron",
            "-",
            "single.yaml",
            {"example": "cron", "run_s": "10", "expect": "^10 ticks, mean"},
            frozenset(),
            hosts=1,
        ),
        Cell(
            "timeout",
            "-",
            "single.yaml",
            {"example": "timeout", "run_s": "10", "expect": "^fired after"},
            frozenset(),
            hosts=1,
        ),
        Cell(
            "policies",
            "-",
            "single.yaml",
            {"example": "policies", "run_s": "30", "args": "--per-run-ms 500", "expect": "^1s LOW_POWER "},
            frozenset(),
            hosts=1,
        ),
        Cell(
            "cpu: isolation path",
            "-",
            "single.yaml",
            {"example": "cpu", "args": "--isolation high", "run_s": "20", "expect": "^cron on cores"},
            frozenset(),
            hosts=1,
        ),
        # The paper's config_options through the cpu example: an explicit core, HIGH_PERFORMANCE, the power level and
        # queue 0 of the data NIC. The queue's interrupt follows the loop on the tiers.
        # The VM's virtio has one shared vector, a WARNING in the log.
        # The NIC is named by the first host's interface from the capabilities ({iface}, substituted by run_cell).
        # One core: a shielded host keeps its range to the choice by topology.
        Cell(
            "cpu: config_options",
            "-",
            "single.yaml",
            {
                "example": "cpu",
                "args": "--isolation high --cores 1 --power high --queues 0 --interface {iface}",
                "run_s": "20",
                "expect": "^cron on cores 1",
            },
            frozenset(),
            hosts=1,
        ),
    ]
    for b in BACKENDS:
        needs = frozenset({CAP_RDMA}) if b == "rdma" else frozenset()
        out.append(
            Cell(
                "vr f=1",
                b,
                "vr.yaml",
                {"backend": b, "f": "1", "requests": "2000", "load": "1", "retransmit_ms": "10", "clients": "1"},
                needs,
                hosts=4,
                timeout_s=900,
            )
        )
        # View 0's primary is SIGKILLed three seconds after its banner, one second into the clients' load.
        # The backups' timer elects the second replica.
        # The play asserts the clients' VR-RESULT and the view-change line of a surviving replica.
        # It asserts the client's own primary-change line too.
        # The load must outlast the kill (one second into it) and the 2 s timer.
        # At the xl170's 700 k ops/s over RDMA 200 000 requests end in 0.3 s, so the tiers run 2 000 000.
        # The VM, at its pace, runs the base count.
        out.append(
            Cell(
                "vr f=1, primary killed",
                b,
                "vr.yaml",
                {
                    "backend": b,
                    "f": "1",
                    "requests": "200000",
                    "load": "8",
                    "retransmit_ms": "50",
                    "clients": "1",
                    "kill_node": "1",
                    "kill_after_s": "3",
                },
                needs,
                hosts=4,
                timeout_s=900,
                overrides={"xl170": {"requests": "2000000"}, "r320": {"requests": "2000000"}},
            )
        )
        out.append(
            Cell(
                "ukharon ring FD",
                b,
                "ukharon.yaml",
                {
                    "backend": b,
                    "hb_ms": "100",
                    "check_ms": "250",
                    "duration": "8",
                    "node_count": "3",
                    "fd_flags": "--topology ring --plane send --detect freeze --sender threads",
                },
                needs,
                hosts=3,
            )
        )
        # The paper's register detector, on every backend: one word register per node under Plane::AUTO.
        # The heartbeat is a local write, the monitor a remote read with the same-value-twice rule.
        out.append(
            Cell(
                "ukharon pull, register plane",
                b,
                "ukharon.yaml",
                {
                    "backend": b,
                    "hb_ms": "100",
                    "check_ms": "250",
                    "duration": "8",
                    "node_count": "3",
                    "fd_flags": "--topology ring --plane register --detect read-twice",
                },
                needs,
                hosts=3,
            )
        )
        # The detectors' kernel twins, over the two backends with an XDP hook.
        # The first is ukharon's ring on the kernel-side receive: three nodes, no kill, as the ring FD cells.
        # It is ukharon_pure: the deadline rule over the state the routine stamps.
        # The second is the detector resident in the kernel, the paper's ukharon_tpure_fp.
        # Its kernel timer exists as the probe alone, so its cell is the probe's play on two hosts.
        # The A/B (analysis/milestone/ab.sh) runs the receive twin with a kill, for the detection latency.
        if b in ("udp", "afxdp"):
            out.append(
                Cell(
                    "ukharon ring FD, kernel twin",
                    b,
                    "ukharon.yaml",
                    {
                        "backend": b,
                        "hb_ms": "100",
                        "check_ms": "250",
                        "duration": "8",
                        "node_count": "3",
                        "fd_flags": "--topology ring --plane xdp --detect deadline",
                    },
                    needs,
                    hosts=3,
                )
            )
            out.append(
                Cell(
                    "ukharon_tpure_fp, kernel timer",
                    b,
                    "ukharon_fp.yaml",
                    {
                        "backend": b,
                        "hb_us": "1000",
                        "x_us": "5000",
                        "run_s": "5",
                        "fd_flags": "--topology ring --plane xdp-timer --detect kernel-timer --probe",
                    },
                    needs,
                    hosts=2,
                )
            )
        # The paper's VR program on the current API (examples/clean/c_vr) through the VR play's `binary`:
        # the normal case with no flags, on UDP and RDMA.
        if b in ("udp", "rdma"):
            out.append(
                Cell(
                    "vr f=1, clean program",
                    b,
                    "vr.yaml",
                    {
                        "backend": b,
                        "f": "1",
                        "clients": "1",
                        "requests": "20000",
                        "load": "8",
                        "retransmit_ms": "50",
                        "vr_flags": "",
                        "binary": "clean/c_vr",
                    },
                    needs,
                    hosts=4,
                    timeout_s=900,
                )
            )
        # The baseline's instrument: the primitives' round trips on three nodes.
        # The baseline runs it under perf stat (analysis/milestone/actions.sh), the matrix for its PRIM-DONE.
        out.append(
            Cell("primitives", b, "primitives.yaml", {"backend": b, "ops": "2000"}, needs, hosts=3, timeout_s=600)
        )
        out.append(
            Cell(
                "registers, message plane",
                b,
                "dsm.yaml",
                {"backend": b, "dsm_mode": "message", "writers": "1", "readers": "1", "ops": "2000", "node_count": "3"},
                needs,
                hosts=3,
                timeout_s=900,
            )
        )
        # The paper's short ABD program on the current API (examples/clean/c_abd) through the same play (its `binary`),
        # on UDP and RDMA: the clean programs are exercised by every matrix.
        if b in ("udp", "rdma"):
            out.append(
                Cell(
                    "registers, message plane, clean program",
                    b,
                    "dsm.yaml",
                    {
                        "backend": b,
                        "dsm_mode": "message",
                        "writers": "1",
                        "readers": "1",
                        "ops": "2000",
                        "node_count": "3",
                        "binary": "clean/c_abd",
                    },
                    needs,
                    hosts=3,
                    timeout_s=900,
                )
            )
        # The message plane gives a killed replica up after the bound, and the quorum of three carries the load.
        # Every backend runs it, soft-RoCE included: the message plane is served by the replica's loop, not its NIC.
        # So a killed process stops answering on rxe too. The kill is timed as in the one-sided cell below.
        # With one replica dead the writer needs every live one.
        # So a client's own bookkeeping must never hold its loop for the liveness bound of the engine.
        # The example sorts its samples off the loop thread for that reason.
        out.append(
            Cell(
                "registers, message plane, killed replica",
                b,
                "dsm.yaml",
                {
                    "backend": b,
                    "dsm_mode": "message",
                    "writers": "1",
                    "readers": "1",
                    "ops": "1000000",
                    "node_count": "4",
                    "kill_node": "4",
                    "kill_after_s": "3",
                },
                needs,
                hosts=4,
                timeout_s=900,
            )
        )
    out += [
        Cell(
            "registers, one-sided plane",
            "rdma",
            "dsm.yaml",
            {
                "backend": "rdma",
                "dsm_mode": "onesided",
                "writers": "1",
                "readers": "1",
                "ops": "2000",
                "node_count": "3",
            },
            frozenset({CAP_RDMA}),
            hosts=3,
            timeout_s=900,
        ),
        # The kill is timed from the replica's DSM-READY line, which a release build prints too.
        # An INFO line is silent in a release build. A kill keyed on one comes after the play's 60 s grace,
        # when every tier's load has ended.
        # Between its readiness and its load abd sleeps 2 s, so kill_after_s 3 lands 1 s into it.
        # The load must then outlast the kill. A load of 1 000 000 ops lasts 5-10 s on the r320 (~100 k ops/s writing,
        # ~210 k reading) and ~30 s on the xl170 (32 k ops/s).
        Cell(
            "registers, one-sided plane, killed replica",
            "rdma",
            "dsm.yaml",
            {
                "backend": "rdma",
                "dsm_mode": "onesided",
                "writers": "1",
                "readers": "1",
                "ops": "1000000",
                "node_count": "4",
                "kill_node": "4",
                "kill_after_s": "3",
            },
            frozenset({CAP_RDMA, CAP_RDMA_HW}),
            hosts=4,
            timeout_s=900,
        ),
        # The r320's RDMA plane over IPoIB too, beside the LAN cells on its RoCE port.
        # It is the native InfiniBand port with the unicast fan-out (no group on an InfiniBand port).
        Cell(
            "registers, message plane, IPoIB",
            "rdma",
            "dsm.yaml",
            {
                "backend": "rdma",
                "dsm_mode": "message",
                "writers": "1",
                "readers": "1",
                "ops": "2000",
                "node_count": "3",
                **IPOIB_PLANE,
            },
            frozenset({CAP_RDMA, CAP_RDMA_HW, CAP_IPOIB}),
            hosts=3,
            timeout_s=900,
        ),
        Cell(
            "registers, one-sided plane, IPoIB",
            "rdma",
            "dsm.yaml",
            {
                "backend": "rdma",
                "dsm_mode": "onesided",
                "writers": "1",
                "readers": "1",
                "ops": "2000",
                "node_count": "3",
                **IPOIB_PLANE,
            },
            frozenset({CAP_RDMA, CAP_RDMA_HW, CAP_IPOIB}),
            hosts=3,
            timeout_s=900,
        ),
        Cell("atomics", "rdma", "atomic.yaml", {}, frozenset({CAP_RDMA}), hosts=2),
        Cell("atomics, four in flight", "rdma", "atomic.yaml", {"inflight": "true"}, frozenset({CAP_RDMA}), hosts=2),
        Cell(
            "passive writes",
            "rdma",
            "demo.yaml",
            {
                "example": "passive",
                "node_count": "2",
                "args": "20",
                "expect": "^Received: 20",
                "expect_host_index": "1",
            },
            frozenset({CAP_RDMA}),
            hosts=2,
        ),
        Cell(
            "ukharon_fp, isolation high",
            "udp",
            "ukharon_fp.yaml",
            {
                "backend": "udp",
                "hb_us": "1000",
                "x_us": "5000",
                "run_s": "5",
                "fd_isolation": "high",
                "fd_flags": "--topology ring --plane send --detect freeze --probe",
            },
            frozenset(),
            hosts=2,
        ),
        # The UDP multicast group, in two cells.
        # One is the detectors' fan-out over a joined group, which checks IGMP over the libvirt network and the
        # switches of the tiers.
        # The other is VR's primary multicasting on UDP by default once a group is configured.
        # The A/B measures that against the loop.
        Cell(
            "broadcast fan-out, multicast group",
            "udp",
            "ukharon_fp.yaml",
            {
                "backend": "udp",
                "fd_flags": "--topology all --plane mcast --detect deadline --probe",
                "hb_us": "1000",
                "x_us": "5000",
                "run_s": "5",
                "fp_node_count": "3",
                "udp_multicast_group": "239.255.13.254",
            },
            frozenset(),
            hosts=3,
        ),
        Cell(
            "vr f=1, multicast group",
            "udp",
            "vr.yaml",
            {
                "backend": "udp",
                "f": "1",
                "requests": "2000",
                "load": "1",
                "retransmit_ms": "10",
                "clients": "1",
                "udp_multicast_group": "239.255.13.254",
            },
            frozenset(),
            hosts=4,
            timeout_s=900,
        ),
        Cell(
            "broadcast fan-out, multicast off",
            "rdma",
            "ukharon_fp.yaml",
            {
                "backend": "rdma",
                "fd_flags": "--topology all --plane mcast --detect deadline --probe",
                "hb_us": "1000",
                "x_us": "5000",
                "run_s": "5",
                "fp_node_count": "3",
                "fd_extra_env": "COMMPASS_RDMA_MULTICAST=off",
            },
            frozenset({CAP_RDMA}),
            hosts=3,
        ),
    ]
    return out


def load_caps(caps_dir: Path | str) -> dict[str, HostCaps]:
    out: dict[str, HostCaps] = {}
    for p in sorted(Path(caps_dir).glob("*.json")):
        d = json.loads(p.read_text())
        out[d["name"]] = HostCaps(
            d["name"],
            d["iface"],
            tuple(d["rdma_devices"]),
            d["driver"],
            d["kernel"],
            int(d.get("rx_queues", 0)),
            str(d.get("tune_state", "unknown")),
            bool(d.get("ipoib", False)),
            bool(d.get("io_uring", False)),
            str(d.get("isolated_cores", "")),
            dict(d.get("tuning", {})),
        )
    return out


def tier_hardware(tier: str, presets_dir: Path | str = PRESETS_DIR) -> str | None:
    """The hardware class of a tier: `params.hardware` of cloudlab/presets/<tier>.json, None for a tier without a preset (the VM)."""
    preset = Path(presets_dir) / f"{tier}.json"
    if not preset.is_file():
        return None
    hardware = json.loads(preset.read_text()).get("params", {}).get("hardware")
    return str(hardware) if hardware else None


def effective_vars(cell: Cell, hardware: str | None) -> dict[str, str]:
    return {**cell.extra_vars, **(cell.overrides.get(hardware, {}) if hardware else {})}


def natural_key(name: str) -> list[object]:
    """`node2` before `node10`: the order the plays slice participants in (`community.general.version_sort`)."""
    return [int(t) if t.isdigit() else t for t in re.split(r"(\d+)", name)]


def plan(table: list[Cell], caps: dict[str, HostCaps], hosts: list[str], tier: str) -> list[tuple[Cell, str | None]]:
    """(cell, None) if the tier can run it, else (cell, reason). Participants are the first `hosts` names in natural order, the order the plays use."""
    ordered = sorted(hosts, key=natural_key)
    out: list[tuple[Cell, str | None]] = []
    for c in table:
        if c.vm_only and tier != "vm":
            out.append((c, c.vm_only_reason))
            continue
        if len(ordered) < c.hosts:
            out.append((c, f"needs {c.hosts} hosts, inventory has {len(ordered)}"))
            continue
        reason = None
        for h in ordered[: c.hosts]:
            if h not in caps:
                reason = f"no capability probe for {h}"
                break
            if CAP_RDMA in c.needs and not caps[h].has_rdma:
                reason = f"{h} has no RDMA device on its cluster interface"
                break
            if CAP_RDMA_HW in c.needs and not caps[h].has_rdma_hw:
                reason = (
                    f"{h}'s RDMA device {caps[h].soft_rdma_device() or '?'} is soft-RoCE, the cell needs a hardware NIC"
                )
                break
            if CAP_IO_URING in c.needs and not caps[h].io_uring:
                reason = f"{h} has no io_uring (liburing on the host, or the kernel refuses it)"
                break
            if CAP_IPOIB in c.needs and not caps[h].ipoib:
                reason = f"{h} has no IPoIB interface"
                break
            if c.needs_state is not None and tune_class(caps[h].tune_state) != c.needs_state:
                reason = f"{h} is {caps[h].tune_state}, the cell needs {c.needs_state}"
                break
        out.append((c, reason))
    return out


Runner = Callable[..., subprocess.CompletedProcess[str]]
# The examples print `backend: X` (the paper's word). A before tree prints `protocol: X`,
# and its log must read as that backend, not as none.
_BACKEND = re.compile(r"(?:backend|protocol):\s*([A-Za-z_]+)")


def selected_backend(stdout: str) -> str | None:
    """The backend the nodes reported, or `mixed: A, B` when they disagree: a tier that silently ran another backend must be visible."""
    seen = list(dict.fromkeys(_BACKEND.findall(stdout)))
    if not seen:
        return None
    return seen[0] if len(seen) == 1 else "mixed: " + ", ".join(seen)


def _text(output: str | bytes | None) -> str:
    if output is None:
        return ""
    return output.decode(errors="replace") if isinstance(output, bytes) else output


# The plays on the commpass_run role. A cell of one of
# them records its run in a result file beside its log, `<logdir>/<slug>.json`
# (docs/internal/reference/results.md), and the role is told the tier.
RESULT_PLAYS = frozenset({"vr.yaml", "dsm.yaml", "load.yaml", "abd_ycsb.yaml", "ukharon.yaml", "ukharon_fp.yaml"})


def slug(key: str) -> str:
    """A cell's key as a file name: `vr f=1 [udp]` -> `vr_f_1_udp` (the stem of the log and the result file)."""
    return re.sub(r"[^A-Za-z0-9]+", "_", key).strip("_")


UNREACHABLE_RC = 4  # ansible-playbook's exit code when a host was unreachable


def _reap(inventory_args: list[str], ansible_dir: Path, runner: Runner, timeout_s: int) -> None:
    reap = ["ansible", "all", *inventory_args, "-b", "-m", "shell", "-a", "pkill -f '[/]examples/' || true"]
    with contextlib.suppress(subprocess.TimeoutExpired, OSError):
        runner(reap, cwd=ansible_dir, capture_output=True, text=True, timeout=min(60, timeout_s))


def run_cell(
    cell: Cell,
    inventories: list[str],
    hardware: str | None,
    logdir: Path,
    *,
    ansible_dir: Path,
    runner: Runner = subprocess.run,
    tier: str = "",
    iface: str | None = None,
) -> Verdict:
    variables = effective_vars(
        cell, hardware
    )  # the scenario's: what the verdict and the matrix's variables column record
    if iface:  # the first host's interface for a cell that names {iface}
        variables = {k: v.replace("{iface}", iface) for k, v in variables.items()}
    logdir.mkdir(parents=True, exist_ok=True)
    results: Path | None = None
    play_vars = dict(variables)  # plus the harness's two, on the command line only
    if cell.playbook in RESULT_PLAYS:
        results = (logdir / (slug(cell.key()) + ".json")).resolve()
        play_vars.update({"results_file": str(results), "run_tier": tier})
    inventory_args: list[str] = []
    for inv in inventories:
        inventory_args += ["-i", str(inv)]
    # Reap the hosts first. A cell whose play hit its timeout leaves its processes running.
    # The next cells on those nodes would fail to bind the port: one stalled ping-pong can cost a matrix seven cells.
    # The reap's own failure is ignored: the play decides.
    _reap(inventory_args, ansible_dir, runner, cell.timeout_s)
    cmd = ["ansible-playbook", *inventory_args, f"commpass/{cell.playbook}", "-e", json.dumps(play_vars)]
    log = logdir / (slug(cell.key()) + ".log")
    head = f"$ {' '.join(cmd)}\nresults: {results if results is not None else '-'}\n"
    transcript = ""
    retried = False  # a host was unreachable on the first attempt
    never_started = False  # the first attempt timed out with no output at all
    r: subprocess.CompletedProcess[str] = subprocess.CompletedProcess(cmd, 1, "", "")
    for attempt in (1, 2):
        try:
            r = runner(cmd, cwd=ansible_dir, capture_output=True, text=True, timeout=cell.timeout_s)
        except subprocess.TimeoutExpired as e:
            partial = f"{_text(e.stdout)}\n{_text(e.stderr)}"
            # No output at all within the timeout: the play never started (the
            # controller stuck before its first task, under load). It gets the same
            # one retry as an unreachable host. A play that ran and stalled keeps
            # its partial transcript (what diagnoses the hang) and is not retried.
            if attempt == 1 and not partial.strip():
                never_started = True
                transcript += f"(timeout after {cell.timeout_s}s with no output)\n(the play never started: retried)\n"
                _reap(inventory_args, ansible_dir, runner, cell.timeout_s)
                continue
            log.write_text(f"{head}{transcript}(timeout after {cell.timeout_s}s)\n{partial}")
            return Verdict(
                cell,
                "warn" if cell.informational else "fail",
                f"timeout after {cell.timeout_s}s",
                log,
                None,
                variables,
                results,
            )
        transcript += f"{r.stdout}\n{r.stderr}"
        # Ansible exits 4 when a host was unreachable. On a loaded controller that is a DNS or SSH
        # hiccup, not the tree's: "Could not resolve hostname" for a node that answers a minute later.
        # So it gets one retry, named in the verdict. A node really down fails twice.
        # Any other failure is the play's and stands.
        if r.returncode == UNREACHABLE_RC and attempt == 1:
            retried = True
            transcript += "\n(a host was unreachable: retried)\n"
            _reap(inventory_args, ansible_dir, runner, cell.timeout_s)
            continue
        break
    log.write_text(f"{head}{transcript}")
    selected = selected_backend(r.stdout)
    if r.returncode != 0:
        reason = f"ansible-playbook exited {r.returncode}" + (" (a host unreachable, twice)" if retried else "")
        # A red play writes no result file (the role's write step comes after the play's assertions).
        return Verdict(cell, "warn" if cell.informational else "fail", reason, log, selected, variables, results)
    why = (
        "retried once: a host was unreachable"
        if retried
        else ("retried once: the play never started (no output within the timeout)" if never_started else "")
    )
    return Verdict(cell, "pass", why, log, selected, variables, results)


def render(tier: str, verdicts: list[Verdict], caps: dict[str, HostCaps], when: str | None = None) -> str:
    when = when or dt.date.today().isoformat()
    lines = [
        f"# Scenario matrix: {tier}",
        "",
        f"Run on {when}. A cell is pass, fail, warn (an informational cell that failed) or unsupported; the reason column says why; the variables column is what the play ran with.",
        "",
        "## Hosts",
        "",
        "| host | interface | RDMA devices | driver | kernel | RX queues | tune state | isolated cores |",
        "|---|---|---|---|---|---|---|---|",
    ]
    for h in sorted(caps.values(), key=lambda c: c.name):
        lines.append(
            f"| {h.name} | {h.iface} | {', '.join(h.rdma_devices) or '-'} | {h.driver} | {h.kernel} | {h.rx_queues} | {h.tune_state} | {h.isolated_cores or '-'} |"
        )
    if any(h.tuning for h in caps.values()):
        lines += [
            "",
            "## Node tuning",
            "",
            "| host | MTU | governor | adaptive rx/tx | rx-usecs/frames | rmem_default | netdev_max_backlog |",
            "|---|---|---|---|---|---|---|",
        ]
        for h in sorted(caps.values(), key=lambda c: c.name):
            t = h.tuning
            lines.append(
                f"| {h.name} | {t.get('mtu', '')} | {t.get('governor', '')} | {t.get('adaptive_rx', '')}/{t.get('adaptive_tx', '')} | {t.get('rx_usecs', '')}/{t.get('rx_frames', '')} | {t.get('rmem_default', '')} | {t.get('netdev_max_backlog', '')} |"
            )
    lines += [
        "",
        "## Cells",
        "",
        "| scenario | backend | status | reason or selected backend | variables |",
        "|---|---|---|---|---|",
    ]
    for v in verdicts:
        detail = v.reason if v.status != "pass" else (v.selected_backend or "")
        variables = " ".join(f"{k}={val}" for k, val in v.variables.items())
        lines.append(f"| {v.cell.scenario} | {v.cell.backend} | {v.status} | {detail} | {variables} |")
    counts = {s: sum(1 for v in verdicts if v.status == s) for s in ("pass", "fail", "warn", "unsupported")}
    lines += [
        "",
        f"pass {counts['pass']}, fail {counts['fail']}, warn {counts['warn']}, unsupported {counts['unsupported']}.",
        "",
    ]
    return "\n".join(lines)


def run_matrix(
    tier: str,
    inventories: list[str],
    caps_dir: Path,
    logdir: Path,
    out: Path,
    *,
    ansible_dir: Path,
    only: str | None = None,
    runner: Runner = subprocess.run,
    presets_dir: Path | str = PRESETS_DIR,
) -> list[Verdict]:
    try:
        pattern = re.compile(only) if only else None
    except re.error as e:
        raise SystemExit(f"invalid --only regex {only!r}: {e}") from e
    caps = load_caps(caps_dir)
    hosts = _hosts_of(inventories, ansible_dir)
    hardware = tier_hardware(tier, presets_dir)
    first = (
        sorted(hosts, key=natural_key)[0] if hosts else None
    )  # the plays' first host, whose interface a cell may name
    iface = caps[first].iface if first in caps else None
    table = [c for c in cells() if pattern is None or pattern.search(c.key())]
    verdicts: list[Verdict] = []
    for cell, reason in plan(table, caps, hosts, tier):
        if reason is not None:
            verdicts.append(Verdict(cell, "unsupported", reason, None, None, effective_vars(cell, hardware)))
            continue
        print(f"running {cell.key()} ...", flush=True)
        v = run_cell(
            cell, inventories, hardware, logdir, ansible_dir=ansible_dir, runner=runner, tier=tier, iface=iface
        )
        print(f"  {v.status} {v.reason}".rstrip(), flush=True)
        verdicts.append(v)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(render(tier, verdicts, caps))
    return verdicts


def _hosts_of(inventories: list[str], ansible_dir: Path) -> list[str]:
    """Host names as Ansible sees them across all inventory sources."""
    cmd = ["ansible-inventory", "--list"]
    for inv in inventories:
        cmd += ["-i", str(inv)]
    r = subprocess.run(cmd, cwd=ansible_dir, capture_output=True, text=True, check=False)
    if r.returncode != 0:
        raise SystemExit(f"cannot read the inventory ({' '.join(cmd)} exited {r.returncode}):\n{r.stderr.strip()}")
    return sorted(json.loads(r.stdout).get("_meta", {}).get("hostvars", {}).keys())
