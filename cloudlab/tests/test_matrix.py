import json
import subprocess
from pathlib import Path

from tools import matrix as m

ROOT_ANSIBLE = Path(__file__).resolve().parents[2] / "ansible"


def caps(tmp_path: Path, hosts: dict[str, list[str]]) -> Path:
    d = tmp_path / "caps"
    d.mkdir()
    for name, devs in hosts.items():
        (d / f"{name}.json").write_text(
            json.dumps({"name": name, "iface": "eth1", "rdma_devices": devs, "driver": "virtio_net", "kernel": "6.8.0"})
        )
    return d


def test_load_caps_reads_every_host(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["rxe0"], "node2": []})
    loaded = m.load_caps(d)
    assert loaded["node1"].has_rdma and not loaded["node2"].has_rdma
    assert loaded["node1"].driver == "virtio_net"


def test_plan_host_count(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["rxe0"], "node2": ["rxe0"], "node3": ["rxe0"]})
    vr = m.Cell("vr f=1", "udp", "vr.yaml", {"backend": "udp", "f": "1"}, frozenset(), hosts=4)
    [(cell, reason)] = m.plan([vr], m.load_caps(d), ["node1", "node2", "node3"], tier="vm")
    assert cell is vr and reason == "needs 4 hosts, inventory has 3"


def test_plan_slices_participants_in_natural_order(tmp_path: Path) -> None:
    # Ten or more hosts: node2 precedes node10, as in the plays. Only the three
    # natural-first hosts carry a probe, so a lexicographic slice (node1,
    # node10, node2) would be reported unsupported.
    d = caps(tmp_path, {"node1": [], "node2": [], "node3": []})
    hosts = [f"node{i}" for i in range(1, 13)]
    c = m.Cell("ukharon ring FD", "udp", "ukharon.yaml", {"node_count": "3"}, frozenset(), hosts=3)
    [(_, reason)] = m.plan([c], m.load_caps(d), hosts, tier="xl170-12")
    assert reason is None
    assert sorted(hosts, key=m.natural_key)[:3] == ["node1", "node2", "node3"]


def test_plan_without_caps_marks_rdma_cells_unsupported(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["rxe0"]})  # node2 has no probe file
    rdma = m.Cell("atomics", "rdma", "atomic.yaml", {}, frozenset({m.CAP_RDMA}), hosts=2)
    [(_, reason)] = m.plan([rdma], m.load_caps(d), ["node1", "node2"], tier="vm")
    assert reason == "no capability probe for node2"


def test_plan_rdma_cell_needs_rdma_on_every_participant(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["rxe0"], "node2": []})
    rdma = m.Cell("atomics", "rdma", "atomic.yaml", {}, frozenset({m.CAP_RDMA}), hosts=2)
    [(_, reason)] = m.plan([rdma], m.load_caps(d), ["node1", "node2"], tier="vm")
    assert reason == "node2 has no RDMA device on its cluster interface"


def test_plan_vm_only_cells_are_unsupported_elsewhere(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": [], "node2": [], "node3": []})
    hc = m.Cell("receive", "auto", "hardcoded.yaml", {"example": "receive"}, frozenset(), hosts=3, vm_only=True)
    [(_, reason)] = m.plan([hc], m.load_caps(d), ["node1", "node2", "node3"], tier="xl170-cleanup-4")
    assert reason == "compiled-in VM peer list"
    [(_, ok)] = m.plan([hc], m.load_caps(d), ["node1", "node2", "node3"], tier="vm")
    assert ok is None


def test_hardware_overrides_change_extra_vars() -> None:
    # Keyed on the HARDWARE, not the preset name: every r320 preset, present
    # and future, gets the IPoIB plane without editing the table.
    cell = m.Cell(
        "registers, one-sided",
        "rdma",
        "dsm.yaml",
        {"backend": "rdma", "dsm_mode": "onesided"},
        frozenset({m.CAP_RDMA}),
        hosts=3,
        overrides={"r320": {"use_ipoib": "true"}},
    )
    assert m.effective_vars(cell, "r320")["use_ipoib"] == "true"
    assert "use_ipoib" not in m.effective_vars(cell, "xl170")
    assert "use_ipoib" not in m.effective_vars(cell, None)


def test_tier_hardware_comes_from_the_preset() -> None:
    presets = Path(__file__).resolve().parents[1] / "presets"
    assert m.tier_hardware("r320-cleanup-9", presets) == "r320"
    assert m.tier_hardware("xl170-cleanup-9", presets) == "xl170"
    assert m.tier_hardware("vm", presets) is None


def test_the_register_cells_run_over_the_lan_and_the_ipoib_cells_over_ipoib(tmp_path: Path) -> None:
    # The port follows the netdev, so the register cells run over the cluster LAN on every tier (on the r320, RoCE
    # port 2). The native InfiniBand plane is its own pair of cells over IPoIB. They need a host with an IPoIB
    # netdev, up or down: the play brings it up.
    presets = Path(__file__).resolve().parents[1] / "presets"
    hw = m.tier_hardware("r320-cleanup-9", presets)
    lan = [c for c in m.cells() if c.playbook == "dsm.yaml" and c.backend == "rdma" and "IPoIB" not in c.scenario]
    assert lan and all("use_ipoib" not in m.effective_vars(c, hw) for c in lan)
    assert all(not c.overrides for c in m.cells() if c.playbook == "dsm.yaml"), (
        "no register cell carries a per-hardware override any more"
    )
    ipoib = [c for c in m.cells() if "IPoIB" in c.scenario]
    assert sorted(c.scenario for c in ipoib) == ["registers, message plane, IPoIB", "registers, one-sided plane, IPoIB"]
    for c in ipoib:
        assert c.backend == "rdma" and c.playbook == "dsm.yaml" and c.hosts == 3
        assert c.extra_vars["use_ipoib"] == "true" and c.needs == frozenset({m.CAP_RDMA, m.CAP_RDMA_HW, m.CAP_IPOIB})
    assert {c.extra_vars["dsm_mode"] for c in ipoib} == {"message", "onesided"}
    # The planner: unsupported without an IPoIB netdev, run with one.
    d = caps(tmp_path, {"node1": ["mlx4_0"], "node2": ["mlx4_0"], "node3": ["mlx4_0"]})
    without = m.plan(ipoib, m.load_caps(d), ["node1", "node2", "node3"], tier="r320-cleanup-9")
    assert all(reason == "node1 has no IPoIB interface" for _, reason in without)
    for name in ("node1", "node2", "node3"):
        f = d / f"{name}.json"
        j = json.loads(f.read_text())
        j["ipoib"] = True
        f.write_text(json.dumps(j))
    with_ipoib = m.plan(ipoib, m.load_caps(d), ["node1", "node2", "node3"], tier="r320-cleanup-9")
    assert all(reason is None for _, reason in with_ipoib)
    assert m.load_caps(d)["node1"].ipoib is True


def test_the_four_in_flight_cell_runs_the_atomic_play_on_two_rdma_hosts() -> None:
    # Two or more one-sided operations in flight to one peer, as a cell of its own.
    cells = [c for c in m.cells() if c.scenario == "atomics, four in flight"]
    assert len(cells) == 1
    c = cells[0]
    assert c.backend == "rdma" and c.playbook == "atomic.yaml" and c.hosts == 2
    assert c.needs == frozenset({m.CAP_RDMA}) and c.extra_vars == {"inflight": "true"}


def test_the_message_plane_killed_replica_cells_run_on_every_backend() -> None:
    # The give-up of the message plane marks a killed replica unreachable and the quorum of three carries the
    # load, on every backend. The cell has the shape of the one-sided cell, without the hardware need.
    cells = [c for c in m.cells() if c.scenario == "registers, message plane, killed replica"]
    assert sorted(c.backend for c in cells) == ["afxdp", "rdma", "udp"]
    for c in cells:
        assert c.playbook == "dsm.yaml" and c.hosts == 4 and m.CAP_RDMA_HW not in c.needs
        assert c.extra_vars["dsm_mode"] == "message" and c.extra_vars["node_count"] == "4"
        assert (
            c.extra_vars["ops"] == "1000000"
            and c.extra_vars["kill_node"] == "4"
            and c.extra_vars["kill_after_s"] == "3"
        )


def test_the_killed_replica_cell_kills_the_fourth_host() -> None:
    # A killed peer during an RDMA run: the one-sided registers cell on four hosts. The fourth, a pure replica,
    # is killed three seconds into the run, and the quorum of three carries the load.
    cells = [c for c in m.cells() if c.scenario == "registers, one-sided plane, killed replica"]
    assert len(cells) == 1
    c = cells[0]
    assert (
        c.backend == "rdma"
        and c.playbook == "dsm.yaml"
        and c.hosts == 4
        and c.needs == frozenset({m.CAP_RDMA, m.CAP_RDMA_HW})
    )
    assert c.extra_vars["dsm_mode"] == "onesided" and c.extra_vars["node_count"] == "4"
    # The kill is timed from the replica's DSM-READY line. The program sleeps 2 s between its readiness and its load, so
    # the kill at 3 s lands 1 s into the load. The load must still be running then. At the xl170's 32 k ops/s a
    # 2000-op load ends in 61 ms. On the r320 (~100 k ops/s writing, ~210 k reading) 200 000 ops end in 1-2 s.
    # So the cell runs 1 000 000 ops.
    assert c.extra_vars["ops"] == "1000000"
    assert c.extra_vars["kill_node"] == "4" and c.extra_vars["kill_after_s"] == "3"


def test_plan_marks_a_hardware_rdma_cell_unsupported_on_soft_roce(tmp_path: Path) -> None:
    # Soft-RoCE keeps serving one-sided reads for a killed process while
    # requests keep flowing, so a cell that kills a peer needs a hardware NIC.
    d = caps(tmp_path, {"node1": ["rxe0"], "node2": ["rxe0"]})
    hw = m.Cell(
        "registers, one-sided plane, killed replica",
        "rdma",
        "dsm.yaml",
        {},
        frozenset({m.CAP_RDMA, m.CAP_RDMA_HW}),
        hosts=2,
    )
    [(_, reason)] = m.plan([hw], m.load_caps(d), ["node1", "node2"], tier="vm")
    assert reason == "node1's RDMA device rxe0 is soft-RoCE, the cell needs a hardware NIC"
    (tmp_path / "hw").mkdir()
    d2 = caps(tmp_path / "hw", {"node1": ["mlx5_0"], "node2": ["mlx4_0"]})
    [(_, reason)] = m.plan([hw], m.load_caps(d2), ["node1", "node2"], tier="xl170-cleanup-9")
    assert reason is None


def test_cells_fix_their_participant_count() -> None:
    # A cell is one playbook run with FIXED variables. The plays that default to every inventory host must be
    # told how many to use, or a nine-node tier runs a different scenario than a three-node one.
    for c in m.cells():
        if c.playbook in ("dsm.yaml", "ukharon.yaml"):
            assert c.extra_vars["node_count"] == str(c.hosts), c.key()


def test_run_cell_passes_hardware_overrides_and_records_them(tmp_path: Path) -> None:
    cell = m.Cell(
        "registers, one-sided",
        "rdma",
        "dsm.yaml",
        {"backend": "rdma"},
        frozenset({m.CAP_RDMA}),
        hosts=3,
        overrides={"r320": {"use_ipoib": "true"}},
    )
    seen: list[list[str]] = []

    def ok(cmd, **kw):
        seen.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

    v = m.run_cell(cell, ["inv.yaml"], "r320", tmp_path, ansible_dir=tmp_path, runner=ok)
    play = seen[-1]  # the reap of the hosts comes first
    passed = json.loads(play[play.index("-e") + 1])
    assert {k: passed[k] for k in ("backend", "use_ipoib")} == {"backend": "rdma", "use_ipoib": "true"}
    # The verdict records the scenario's variables only, and so does the matrix's variables column, which
    # `compare` reads. The result file's path and the tier, which the harness adds, stay off it.
    assert v.variables == {"backend": "rdma", "use_ipoib": "true"}


def test_run_cell_reaps_the_hosts_before_the_play(tmp_path: Path) -> None:
    # A cell whose play hit its timeout leaves its processes running, and the next cells on those nodes fail to
    # bind the port. The runner reaps every host before each cell, and a reap that fails or hangs changes
    # nothing (the play decides).
    cell = m.Cell("discover", "auto", "discover.yaml", {}, frozenset(), hosts=2, timeout_s=1)
    seen: list[list[str]] = []

    def recording(cmd, **kw):
        seen.append(cmd)
        if cmd[0] == "ansible":
            assert kw["timeout"] <= 1
            raise subprocess.TimeoutExpired(cmd, kw["timeout"])
        return subprocess.CompletedProcess(cmd, 0, stdout="node1 | backend: UDP\n", stderr="")

    v = m.run_cell(cell, ["a.yaml", "b.yaml"], "vm", tmp_path, ansible_dir=tmp_path, runner=recording)
    assert len(seen) == 2
    assert seen[0][:6] == ["ansible", "all", "-i", "a.yaml", "-i", "b.yaml"]
    assert "pkill -f '[/]examples/'" in " ".join(seen[0]) and "-b" in seen[0]
    assert seen[1][0] == "ansible-playbook" and seen[1][1:5] == ["-i", "a.yaml", "-i", "b.yaml"]
    assert v.status == "pass" and v.selected_backend == "UDP"


def test_render_shows_the_variables_each_cell_ran_with(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["mlx4_0"]})
    c = m.Cell("registers, one-sided plane", "rdma", "dsm.yaml", {"backend": "rdma"}, frozenset({m.CAP_RDMA}), hosts=3)
    v = m.Verdict(c, "pass", "", None, "RDMA", {"backend": "rdma", "use_ipoib": "true", "node_count": "3"})
    text = m.render("r320-cleanup-9", [v], m.load_caps(d), when="2026-10-06")
    assert "| registers, one-sided plane | rdma | pass | RDMA | backend=rdma use_ipoib=true node_count=3 |" in text


def test_selected_backend_reports_disagreement(tmp_path: Path) -> None:
    cell = m.Cell("pingpong", "auto", "pingpong.yaml", {}, frozenset(), hosts=2)

    def mixed(cmd, **kw):
        out = "node1 | backend: RDMA\nnode2 | backend: UDP\n"
        return subprocess.CompletedProcess(cmd, 0, stdout=out, stderr="")

    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=mixed)
    assert v.selected_backend == "mixed: RDMA, UDP"


def test_run_cell_real_subprocess_timeout_keeps_the_partial_transcript(tmp_path: Path) -> None:
    # Through the DEFAULT runner: a real child that outlives its budget is killed, counted as a failure, and
    # its output so far kept.
    cell = m.Cell("hang", "-", "single.yaml", {}, frozenset(), hosts=1, timeout_s=1)

    def slow(cmd, **kw):
        return subprocess.run(["sh", "-c", "echo started; sleep 5"], **kw)  # noqa: PLW1510 (the caller's keywords decide)

    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=slow)
    assert v.status == "fail" and v.reason == "timeout after 1s"
    assert v.log is not None and "started" in v.log.read_text()


def test_cmd_matrix_exit_code_follows_the_cells(monkeypatch, tmp_path: Path) -> None:
    import argparse

    from tools import cli

    c = m.Cell("discover", "auto", "discover.yaml", {}, frozenset(), hosts=2)
    args = argparse.Namespace(
        tier="vm",
        inventory=["inv.yaml"],
        caps_dir=str(tmp_path),
        logdir=str(tmp_path),
        out=str(tmp_path / "out.md"),
        ansible_dir=str(tmp_path),
        only=None,
    )
    monkeypatch.setattr(m, "run_matrix", lambda *a, **k: [m.Verdict(c, "pass", "", None, "UDP")])
    assert cli.cmd_matrix(args) == 0
    monkeypatch.setattr(
        m, "run_matrix", lambda *a, **k: [m.Verdict(c, "fail", "ansible-playbook exited 2", None, None)]
    )
    assert cli.cmd_matrix(args) == 1


def test_run_cell_timeout_is_a_failure(tmp_path: Path) -> None:
    cell = m.Cell("cron", "-", "single.yaml", {"example": "cron"}, frozenset(), hosts=1, timeout_s=1)

    def hanging(cmd, **kw):
        raise subprocess.TimeoutExpired(cmd, kw["timeout"])

    v = m.run_cell(cell, ["inv.yaml"], "vm", tmp_path, ansible_dir=tmp_path, runner=hanging)
    assert v.status == "fail" and v.reason == "timeout after 1s"


def test_run_cell_records_rc_and_log(tmp_path: Path) -> None:
    cell = m.Cell("discover", "auto", "discover.yaml", {}, frozenset(), hosts=2)

    def failing(cmd, **kw):
        return subprocess.CompletedProcess(cmd, 2, stdout="fatal: boom\n", stderr="")

    v = m.run_cell(cell, ["inv.yaml"], "vm", tmp_path, ansible_dir=tmp_path, runner=failing)
    assert v.status == "fail" and v.reason == "ansible-playbook exited 2"
    assert v.log is not None and "boom" in v.log.read_text()


def test_selected_backend_is_parsed(tmp_path: Path) -> None:
    cell = m.Cell("pingpong", "auto", "pingpong.yaml", {"iterations": "1000"}, frozenset(), hosts=2)

    def ok(cmd, **kw):
        out = "node1 | Discovery completed; backend: RDMA\nnode2 | Discovery completed; backend: RDMA\n"
        return subprocess.CompletedProcess(cmd, 0, stdout=out, stderr="")

    v = m.run_cell(cell, ["inv.yaml"], "vm", tmp_path, ansible_dir=tmp_path, runner=ok)
    assert v.status == "pass" and v.selected_backend == "RDMA"


def test_render_has_one_row_per_cell_and_the_legend(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": ["rxe0"]})
    c1 = m.Cell("discover", "auto", "discover.yaml", {}, frozenset(), hosts=2)
    c2 = m.Cell("atomics", "rdma", "atomic.yaml", {}, frozenset({m.CAP_RDMA}), hosts=2)
    verdicts = [
        m.Verdict(c1, "pass", "", None, "RDMA"),
        m.Verdict(c2, "unsupported", "no capability probe for node2", None, None),
    ]
    text = m.render("vm", verdicts, m.load_caps(d), when="2026-09-27")
    assert "| discover | auto | pass | RDMA |" in text
    assert "| atomics | rdma | unsupported | no capability probe for node2 |" in text
    assert "node1 | eth1 | rxe0 | virtio_net | 6.8.0" in text


def test_load_caps_reads_the_node_state_and_defaults_old_probes(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "eth1",
                "rdma_devices": [],
                "driver": "virtio_net",
                "kernel": "6.8.0",
                "rx_queues": 1,
                "tune_state": "tuned",
            }
        )
    )
    (d / "node2.json").write_text(
        json.dumps({"name": "node2", "iface": "eth1", "rdma_devices": [], "driver": "virtio_net", "kernel": "6.8.0"})
    )
    loaded = m.load_caps(d)
    assert loaded["node1"].rx_queues == 1 and loaded["node1"].tune_state == "tuned"
    assert loaded["node2"].rx_queues == 0 and loaded["node2"].tune_state == "unknown"


def test_render_shows_the_node_state(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "enp8s0d1",
                "rdma_devices": ["ibp8s0"],
                "driver": "mlx4_core",
                "kernel": "7.0.0",
                "rx_queues": 1,
                "tune_state": "tuned",
            }
        )
    )
    text = m.render("r320-cleanup-9", [], m.load_caps(d), when="2026-10-07")
    assert "| host | interface | RDMA devices | driver | kernel | RX queues | tune state |" in text
    assert "| node1 | enp8s0d1 | ibp8s0 | mlx4_core | 7.0.0 | 1 | tuned |" in text


def test_sanitizer_cells_exist_and_both_are_gates() -> None:
    by_key = {c.key(): c for c in m.cells()}
    asan = by_key["unit tests (asan) [-]"]
    tsan = by_key["unit tests (tsan) [-]"]
    assert asan.extra_vars == {"build_preset": "asan", "build_first": "true"} and not asan.informational
    # the TSan cell is a gate, not informational: the loop makes the library one thread
    assert tsan.extra_vars == {"build_preset": "tsan", "build_first": "true"} and not tsan.informational
    assert asan.vm_only and tsan.vm_only
    # a hardware tier reports WHY the cell does not run there, not the examples' reason
    assert asan.vm_only_reason == tsan.vm_only_reason == "sanitizer build on the VM only"


def test_an_informational_cell_that_fails_is_a_warning(tmp_path: Path) -> None:
    cell = m.Cell(
        "unit tests (tsan)", "-", "unit_tests.yaml", {"build_preset": "tsan"}, frozenset(), hosts=1, informational=True
    )

    def failing(cmd, **kw):
        return subprocess.CompletedProcess(cmd, 2, stdout="ThreadSanitizer: data race\n", stderr="")

    v = m.run_cell(cell, ["inv.yaml"], "vm", tmp_path, ansible_dir=tmp_path, runner=failing)
    assert v.status == "warn" and "exited 2" in v.reason


def test_cmd_matrix_ignores_warnings_in_its_exit_code(monkeypatch, tmp_path: Path) -> None:
    import argparse

    from tools import cli

    c = m.Cell("unit tests (tsan)", "-", "unit_tests.yaml", {}, frozenset(), hosts=1, informational=True)
    args = argparse.Namespace(
        tier="vm",
        inventory=["inv.yaml"],
        caps_dir=str(tmp_path),
        logdir=str(tmp_path),
        out=str(tmp_path / "out.md"),
        ansible_dir=str(tmp_path),
        only=None,
    )
    monkeypatch.setattr(
        m, "run_matrix", lambda *a, **k: [m.Verdict(c, "warn", "ansible-playbook exited 2", None, None)]
    )
    assert cli.cmd_matrix(args) == 0


def test_render_counts_warnings(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": []})
    c = m.Cell("unit tests (tsan)", "-", "unit_tests.yaml", {}, frozenset(), hosts=1, informational=True)
    text = m.render(
        "vm", [m.Verdict(c, "warn", "ansible-playbook exited 2", None, None)], m.load_caps(d), when="2026-10-07"
    )
    assert "pass 0, fail 0, warn 1, unsupported 0." in text


def test_no_cell_is_vm_only_for_a_compiled_in_peer_list() -> None:
    # every demo takes name=ip peers, so no cell is pinned to the VM for that reason
    for c in m.cells():
        assert not (c.vm_only and c.vm_only_reason == "compiled-in VM peer list"), c.key()


def test_demo_cells_name_what_they_expect() -> None:
    # the demos exit on their own and print what they demonstrate; each cell asserts a line
    for c in m.cells():
        if c.playbook in ("demo.yaml", "single.yaml"):
            assert c.extra_vars.get("expect"), c.key()
        assert c.playbook != "hardcoded.yaml", c.key()


def test_detector_cells_name_their_flag_set() -> None:
    # the detector cells run the folded `fd` with an explicit flag set
    for c in m.cells():
        if c.playbook in ("ukharon.yaml", "ukharon_fp.yaml"):
            assert c.extra_vars.get("fd_flags", "").startswith("--topology "), c.key()
            assert "example" not in c.extra_vars and "fd_example" not in c.extra_vars, c.key()


def test_tune_class_folds_default_into_stock() -> None:
    # default is the recorded stock state put back: one class for comparison
    assert m.tune_class("stock") == m.tune_class("default") == "stock"
    assert m.tune_class("tuned") == "tuned" and m.tune_class("unknown") == "unknown"


def test_load_caps_reads_the_tuning_facts_and_defaults_old_probes(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "eth1",
                "rdma_devices": [],
                "driver": "virtio_net",
                "kernel": "6.8.0",
                "rx_queues": 1,
                "tune_state": "tuned",
                "tuning": {
                    "mtu": "3000",
                    "governor": "performance",
                    "adaptive_rx": "off",
                    "adaptive_tx": "off",
                    "rmem_default": "33554432",
                    "netdev_max_backlog": "300000",
                },
            }
        )
    )
    (d / "node2.json").write_text(
        json.dumps({"name": "node2", "iface": "eth1", "rdma_devices": [], "driver": "virtio_net", "kernel": "6.8.0"})
    )
    loaded = m.load_caps(d)
    assert loaded["node1"].tuning["mtu"] == "3000" and loaded["node2"].tuning == {}


def test_render_shows_the_node_tuning_when_a_probe_carries_it(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "enp8s0d1",
                "rdma_devices": ["ibp8s0"],
                "driver": "mlx4_core",
                "kernel": "7.0.0",
                "rx_queues": 1,
                "tune_state": "tuned",
                "tuning": {
                    "mtu": "3000",
                    "governor": "performance",
                    "adaptive_rx": "off",
                    "adaptive_tx": "off",
                    "rmem_default": "33554432",
                    "netdev_max_backlog": "300000",
                },
            }
        )
    )
    text = m.render("r320-cleanup-9", [], m.load_caps(d), when="2026-10-12")
    assert "## Node tuning" in text
    assert "| host | MTU | governor | adaptive rx/tx | rx-usecs/frames | rmem_default | netdev_max_backlog |" in text
    assert "| node1 | 3000 | performance | off/off | / | 33554432 | 300000 |" in text


def test_render_omits_the_tuning_table_for_old_probes(tmp_path: Path) -> None:
    d = caps(tmp_path, {"node1": []})
    assert "## Node tuning" not in m.render("vm", [], m.load_caps(d), when="2026-10-12")


def test_a_cell_may_need_a_tune_state(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    for name, state in (("node1", "tuned"), ("node2", "default")):
        (d / f"{name}.json").write_text(
            json.dumps(
                {
                    "name": name,
                    "iface": "eth1",
                    "rdma_devices": [],
                    "driver": "mlx4_core",
                    "kernel": "7.0.0",
                    "rx_queues": 1,
                    "tune_state": state,
                }
            )
        )
    stock_only = m.Cell("registers, message plane", "afxdp", "dsm.yaml", {}, frozenset(), hosts=2, needs_state="stock")
    [(_, reason)] = m.plan([stock_only], m.load_caps(d), ["node1", "node2"], tier="r320-cleanup-9")
    assert reason == "node1 is tuned, the cell needs stock"
    any_state = m.Cell("registers, message plane", "afxdp", "dsm.yaml", {}, frozenset(), hosts=2)
    assert m.plan([any_state], m.load_caps(d), ["node1", "node2"], tier="r320-cleanup-9") == [(any_state, None)]


def test_the_probe_and_the_table_carry_the_coalescing_values(tmp_path: Path) -> None:
    # "adaptive on/off" alone cannot tell coalescing off from untouched
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "enp8s0d1",
                "rdma_devices": ["ibp8s0"],
                "driver": "mlx4_core",
                "kernel": "7.0.0",
                "rx_queues": 1,
                "tune_state": "tuned",
                "tuning": {
                    "mtu": "3000",
                    "governor": "performance",
                    "adaptive_rx": "on",
                    "adaptive_tx": "n/a",
                    "rx_usecs": "0",
                    "rx_frames": "1",
                    "rmem_default": "33554432",
                    "netdev_max_backlog": "300000",
                },
            }
        )
    )
    text = m.render("r320-cleanup-9", [], m.load_caps(d), when="2026-10-12")
    assert "| host | MTU | governor | adaptive rx/tx | rx-usecs/frames | rmem_default | netdev_max_backlog |" in text
    assert "| node1 | 3000 | performance | on/n/a | 0/1 | 33554432 | 300000 |" in text
    probe = (ROOT_ANSIBLE / "commpass" / "capabilities.yaml").read_text()
    assert "rx_usecs=" in probe and "rx_frames=" in probe


def test_the_two_instances_cell_runs_everywhere_without_a_capability(tmp_path: Path) -> None:
    # Two instances in one process as a cell: pingpong --pair hosts both parties as two instances over the
    # loopback on one host. UDP there needs no capability, so every tier runs it.
    cells = [c for c in m.cells() if c.scenario == "pingpong verify, two instances in one process"]
    assert len(cells) == 1
    c = cells[0]
    assert c.backend == "udp" and c.playbook == "single.yaml" and c.hosts == 1 and c.needs == frozenset()
    assert (
        "--pair" in c.extra_vars["args"]
        and "--verify" in c.extra_vars["args"]
        and "--backend udp" in c.extra_vars["args"]
    )
    assert c.extra_vars["example"] == "pingpong"
    d = caps(tmp_path, {"node1": []})
    [(cell, reason)] = m.plan([c], m.load_caps(d), ["node1"], tier="vm")
    assert cell is c and reason is None


def _ok_runner(calls: list[list[str]]):
    def runner(cmd, **kw):
        calls.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, "Discovery completed; backend: UDP\n", "")

    return runner


def test_the_six_result_plays_get_a_results_file_beside_their_log(tmp_path: Path):
    """A cell of a play on the commpass_run role records its run in a result file next to its log."""
    cell = next(c for c in m.cells() if c.playbook == "vr.yaml")
    calls: list[list[str]] = []
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, tier="vm", ansible_dir=tmp_path, runner=_ok_runner(calls))
    play_cmd = calls[-1]
    variables = json.loads(play_cmd[play_cmd.index("-e") + 1])
    assert variables["results_file"] == str(tmp_path / (m.slug(cell.key()) + ".json"))
    assert variables["run_tier"] == "vm"
    assert v.results == tmp_path / (m.slug(cell.key()) + ".json")
    assert v.log is not None and v.log.read_text().splitlines()[1] == f"results: {v.results}"
    assert (
        frozenset({"vr.yaml", "dsm.yaml", "load.yaml", "abd_ycsb.yaml", "ukharon.yaml", "ukharon_fp.yaml"})
        == m.RESULT_PLAYS
    )


def test_a_play_without_a_result_file_gets_none(tmp_path: Path):
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    calls: list[list[str]] = []
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, tier="vm", ansible_dir=tmp_path, runner=_ok_runner(calls))
    play_cmd = calls[-1]
    variables = json.loads(play_cmd[play_cmd.index("-e") + 1])
    assert "results_file" not in variables and "run_tier" not in variables and v.results is None


def _flaky_runner(codes: list[int]):
    """A runner whose play exits with the next code of `codes` on each call (the reaps return 0)."""
    calls: list[list[str]] = []

    def runner(cmd, **kw):
        calls.append(cmd)
        if cmd[0] == "ansible-playbook":
            rc = codes.pop(0)
            return subprocess.CompletedProcess(
                cmd, rc, "Discovery completed; backend: UDP\n" if rc == 0 else "", "UNREACHABLE" if rc == 4 else ""
            )
        return subprocess.CompletedProcess(cmd, 0, "", "")

    return runner, calls


def test_a_cell_whose_play_lost_a_host_is_retried_once(tmp_path: Path) -> None:
    """Ansible exits 4 when a host was unreachable: on a loaded controller that is a DNS or SSH hiccup, not a fault
    of the tree. A matrix on the xl170 lost seven RDMA cells to "Could not resolve hostname" while every node
    answered a minute later. One retry, named in the verdict; a node really down fails twice."""
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    runner, calls = _flaky_runner([4, 0])
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=runner)
    assert v.status == "pass" and v.reason == "retried once: a host was unreachable"
    assert sum(1 for c in calls if c[0] == "ansible-playbook") == 2
    assert v.log is not None and "(a host was unreachable: retried)" in v.log.read_text()


def test_a_cell_whose_play_loses_a_host_twice_fails(tmp_path: Path) -> None:
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    runner, calls = _flaky_runner([4, 4])
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=runner)
    assert v.status == "fail" and v.reason == "ansible-playbook exited 4 (a host unreachable, twice)"
    assert sum(1 for c in calls if c[0] == "ansible-playbook") == 2


def test_a_failing_play_is_not_retried(tmp_path: Path) -> None:
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    runner, calls = _flaky_runner([2, 0])
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=runner)
    assert v.status == "fail" and v.reason == "ansible-playbook exited 2"
    assert sum(1 for c in calls if c[0] == "ansible-playbook") == 1


def _timeout_then_ok_runner(first_output: str):
    """A runner whose play times out the first time (with `first_output` as its partial stdout) and passes the second."""
    calls: list[list[str]] = []

    def runner(cmd, **kw):
        calls.append(cmd)
        if cmd[0] != "ansible-playbook":
            return subprocess.CompletedProcess(cmd, 0, "", "")
        if sum(1 for c in calls if c[0] == "ansible-playbook") == 1:
            raise subprocess.TimeoutExpired(cmd, kw.get("timeout", 1), output=first_output, stderr="")
        return subprocess.CompletedProcess(cmd, 0, "Discovery completed; backend: UDP\n", "")

    return runner, calls


def test_a_timeout_with_no_output_at_all_is_retried_once(tmp_path: Path) -> None:
    """The play never started (the controller stuck before its first task, under load). A matrix on the r320 lost
    `pingpong [auto]` that way, to a 600 s timeout with an empty transcript. One retry, named."""
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    runner, calls = _timeout_then_ok_runner("")
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=runner)
    assert v.status == "pass" and v.reason == "retried once: the play never started (no output within the timeout)"
    assert sum(1 for c in calls if c[0] == "ansible-playbook") == 2
    assert v.log is not None and "(the play never started: retried)" in v.log.read_text()


def test_a_timeout_of_a_play_that_ran_is_not_retried(tmp_path: Path) -> None:
    """A stalled play keeps its partial transcript (what diagnoses the hang) and is not retried."""
    cell = next(c for c in m.cells() if c.playbook == "pingpong.yaml")
    runner, calls = _timeout_then_ok_runner("PLAY [all]\nTASK [Run examples/pingpong]\n")
    v = m.run_cell(cell, ["inv.yaml"], None, tmp_path, ansible_dir=tmp_path, runner=runner)
    assert v.status == "fail" and v.reason.startswith("timeout after")
    assert sum(1 for c in calls if c[0] == "ansible-playbook") == 1
    assert v.log is not None and "TASK [Run examples/pingpong]" in v.log.read_text()


def test_selected_backend_reads_the_backend_line() -> None:
    """The examples print `backend: X` (the paper's word)."""
    assert m.selected_backend("node1 | Discovery completed; backend: RDMA\n") == "RDMA"


def test_selected_backend_reads_the_old_protocol_line_too() -> None:
    """An older tree prints `protocol: X` only; its log is that backend, not none."""
    assert m.selected_backend("node1 | Using protocol: RDMA\nnode2 | Discovery completed; protocol: RDMA\n") == "RDMA"


def test_selected_backend_reports_a_disagreement_across_the_two_spellings() -> None:
    assert (
        m.selected_backend("node1 | Using protocol: UDP\nnode2 | Discovery completed; backend: RDMA\n")
        == "mixed: UDP, RDMA"
    )


def test_the_multicast_group_cells_set_the_group_on_udp() -> None:
    # The two cells that give the UDP backend a group are the fan-out of the detectors and VR. They carry the
    # group as the variable of the plays, on UDP, with the participant counts of their shapes.
    cells = {
        c.scenario: c
        for c in m.cells()
        if c.scenario in ("broadcast fan-out, multicast group", "vr f=1, multicast group")
    }
    assert set(cells) == {"broadcast fan-out, multicast group", "vr f=1, multicast group"}
    for c in cells.values():
        assert c.backend == "udp" and c.extra_vars["udp_multicast_group"] == "239.255.13.254"
    assert (
        cells["broadcast fan-out, multicast group"].playbook == "ukharon_fp.yaml"
        and cells["broadcast fan-out, multicast group"].hosts == 3
    )
    assert cells["vr f=1, multicast group"].playbook == "vr.yaml" and cells["vr f=1, multicast group"].hosts == 4


def test_load_caps_reads_the_isolated_cores_and_render_shows_them(tmp_path: Path) -> None:
    d = tmp_path / "caps"
    d.mkdir()
    (d / "node1.json").write_text(
        json.dumps(
            {
                "name": "node1",
                "iface": "ens1f1np1",
                "rdma_devices": ["mlx5_1"],
                "driver": "mlx5_core",
                "kernel": "7.0.0",
                "rx_queues": 20,
                "tune_state": "stock",
                "isolated_cores": "2-19",
            }
        )
    )
    (d / "node2.json").write_text(
        json.dumps(
            {
                "name": "node2",
                "iface": "ens1f1np1",
                "rdma_devices": ["mlx5_1"],
                "driver": "mlx5_core",
                "kernel": "7.0.0",
            }
        )
    )
    caps = m.load_caps(d)
    assert caps["node1"].isolated_cores == "2-19" and caps["node2"].isolated_cores == ""
    text = m.render("xl170-cleanup-9", [], caps, when="2026-10-29")
    assert "| host | interface | RDMA devices | driver | kernel | RX queues | tune state | isolated cores |" in text
    assert "| node1 | ens1f1np1 | mlx5_1 | mlx5_core | 7.0.0 | 20 | stock | 2-19 |" in text
    assert "| node2 | ens1f1np1 | mlx5_1 | mlx5_core | 7.0.0 | 0 | unknown | - |" in text


def test_the_config_options_cell_sets_a_core_the_power_level_and_the_queue_everywhere() -> None:
    cell = next(c for c in m.cells() if c.key() == "cpu: config_options [-]")
    assert cell.playbook == "single.yaml" and cell.hosts == 1
    args = cell.extra_vars["args"]
    for word in ("--isolation high", "--cores 1", "--power high", "--queues 0", "--interface {iface}"):
        assert word in args, word
    assert cell.extra_vars["expect"] == "^cron on cores 1"
    assert not cell.overrides, "one cell on every tier: no per-hardware override"
    for hardware in ("xl170", "r320", None):
        assert m.effective_vars(cell, hardware)["args"] == args


def test_run_cell_substitutes_the_first_hosts_interface(tmp_path: Path) -> None:
    seen: list[list[str]] = []

    def runner(cmd, **kw):  # type: ignore[no-untyped-def]
        seen.append(list(cmd))
        return subprocess.CompletedProcess(cmd, 0, "ok", "")

    cell = next(c for c in m.cells() if c.key() == "cpu: config_options [-]")
    m.run_cell(cell, [], "xl170", tmp_path / "logs", ansible_dir=tmp_path, runner=runner, iface="ens1f1np1")
    play = next(c for c in seen if any("single.yaml" in w for w in c))
    extra = json.loads(play[play.index("-e") + 1])
    assert "--interface ens1f1np1" in extra["args"] and "{iface}" not in extra["args"]


def test_the_primary_killed_cells_run_on_every_backend() -> None:
    # The primary of view 0 is killed three seconds after its banner on every backend; the play asserts the
    # view-change line of a surviving replica besides the clients' VR-RESULT.
    cells = [c for c in m.cells() if c.scenario == "vr f=1, primary killed"]
    assert sorted(c.backend for c in cells) == ["afxdp", "rdma", "udp"]
    for c in cells:
        assert c.playbook == "vr.yaml" and c.hosts == 4 and c.timeout_s == 900
        assert c.extra_vars["kill_node"] == "1" and c.extra_vars["kill_after_s"] == "3"
        assert (
            c.extra_vars["requests"] == "200000"
            and c.extra_vars["load"] == "8"
            and c.extra_vars["retransmit_ms"] == "50"
        )
        assert (m.CAP_RDMA in c.needs) == (c.backend == "rdma")
        # The load must outlast the kill on the fast tiers: 700 k ops/s over RDMA on the xl170 ends 200 000
        # requests before the kill. The VM keeps the base count.
        assert c.overrides == {"xl170": {"requests": "2000000"}, "r320": {"requests": "2000000"}}
        assert (
            m.effective_vars(c, "xl170")["requests"] == "2000000" and m.effective_vars(c, None)["requests"] == "200000"
        )


def test_the_io_uring_pingpong_cell_needs_the_capability() -> None:
    """The plug-in example runs the ping-pong on the hosts whose probe says they have liburing and a kernel that
    allows io_uring. Elsewhere the cell is unsupported, not failed."""
    cells = [c for c in m.cells() if c.backend == "io_uring"]
    assert [c.scenario for c in cells] == ["pingpong"]
    assert cells[0].needs == frozenset({m.CAP_IO_URING})
    assert cells[0].extra_vars["backend"] == "io_uring"
    assert cells[0].playbook == "pingpong.yaml"


def test_plan_io_uring_cell_needs_the_probe_fact(tmp_path: Path) -> None:
    """The io_uring cell runs where the probe of every participant says io_uring. A host without it makes the cell
    unsupported by name."""
    d = tmp_path / "caps"
    d.mkdir()
    for name, has in (("node1", True), ("node2", False)):
        (d / f"{name}.json").write_text(
            json.dumps(
                {
                    "name": name,
                    "iface": "eth1",
                    "rdma_devices": [],
                    "driver": "virtio_net",
                    "kernel": "6.8.0",
                    "io_uring": has,
                }
            )
        )
    cell = m.Cell(
        "pingpong", "io_uring", "pingpong.yaml", {"backend": "io_uring"}, frozenset({m.CAP_IO_URING}), hosts=2
    )
    [(planned, reason)] = m.plan([cell], m.load_caps(d), ["node1", "node2"], tier="vm")
    assert planned is cell and reason == "node2 has no io_uring (liburing on the host, or the kernel refuses it)"
    (d / "node2.json").write_text(
        json.dumps(
            {
                "name": "node2",
                "iface": "eth1",
                "rdma_devices": [],
                "driver": "virtio_net",
                "kernel": "6.8.0",
                "io_uring": True,
            }
        )
    )
    [(planned, reason)] = m.plan([cell], m.load_caps(d), ["node1", "node2"], tier="vm")
    assert reason is None


def test_the_kernel_twin_detector_cells_run_on_the_two_xdp_backends() -> None:
    # The detectors' kernel twins are matrix cells over UDP and AF_XDP (the two backends with an XDP hook). One is
    # ukharon's ring on the kernel-side receive (the deadline rule): three nodes, no kill, as the ring FD cells.
    # The other is the kernel timer, which the detector example has as the paper's probe alone (ukharon_tpure_fp),
    # so its cell is the probe's play on two hosts.
    twins = [c for c in m.cells() if c.scenario in ("ukharon ring FD, kernel twin", "ukharon_tpure_fp, kernel timer")]
    assert sorted((c.scenario, c.backend) for c in twins) == [
        ("ukharon ring FD, kernel twin", "afxdp"),
        ("ukharon ring FD, kernel twin", "udp"),
        ("ukharon_tpure_fp, kernel timer", "afxdp"),
        ("ukharon_tpure_fp, kernel timer", "udp"),
    ]
    for c in twins:
        assert c.needs == frozenset() and c.extra_vars["backend"] == c.backend
        assert "kill_node" not in c.extra_vars, "the matrix's detector cells run without a kill"
        if c.scenario.endswith("twin"):
            assert c.playbook == "ukharon.yaml" and c.hosts == 3 and c.extra_vars["node_count"] == "3"
            assert c.extra_vars["fd_flags"] == "--topology ring --plane xdp --detect deadline"
        else:
            assert c.playbook == "ukharon_fp.yaml" and c.hosts == 2
            assert c.extra_vars["fd_flags"] == "--topology ring --plane xdp-timer --detect kernel-timer --probe"


def test_the_window_64_cell_pins_its_process_away_from_the_interrupt_core():
    # Unpinned, the window-64 AF_XDP ping-pong reads two modes, 6.4 against 15.5 µs on the tuned r320. The mode
    # depends on whether the scheduler places the process on the core of the interrupts (CPU0) or elsewhere.
    # The cell pins both parties to the last core of the host, which the tuning keeps free of interrupts.
    cells = [c for c in m.cells() if c.scenario == "pingpong verify, window 64"]
    assert cells and all(c.extra_vars.get("pin_core") == "last" for c in cells)


def test_the_clean_register_program_has_its_cell_on_the_message_plane() -> None:
    """The paper's short ABD program on the current API (examples/clean/c_abd) runs the register play through its
    `binary` variable, on UDP and RDMA. Every matrix therefore exercises the clean programs."""
    cells = [c for c in m.cells() if c.scenario == "registers, message plane, clean program"]
    assert {c.backend for c in cells} == {"udp", "rdma"}
    for c in cells:
        assert (
            c.playbook == "dsm.yaml"
            and c.extra_vars["binary"] == "clean/c_abd"
            and c.extra_vars["dsm_mode"] == "message"
        )


def test_the_primitives_cell_runs_on_every_backend_with_three_hosts() -> None:
    """The instrument of the baseline, one cell per backend."""
    cells = [c for c in m.cells() if c.scenario == "primitives"]
    assert {c.backend for c in cells} == {"udp", "afxdp", "rdma"}
    for c in cells:
        assert c.playbook == "primitives.yaml" and c.hosts == 3 and c.extra_vars["backend"] == c.backend


def test_the_clean_vr_program_has_its_cell() -> None:
    """The paper's VR program on the current API runs end to end through the `binary` of the VR play, on UDP and
    RDMA. It takes no flags (its normal case takes none)."""
    cells = [c for c in m.cells() if c.scenario == "vr f=1, clean program"]
    assert {c.backend for c in cells} == {"udp", "rdma"}
    for c in cells:
        assert (
            c.playbook == "vr.yaml"
            and c.extra_vars["binary"] == "clean/c_vr"
            and c.extra_vars.get("vr_flags", "") == ""
        )
