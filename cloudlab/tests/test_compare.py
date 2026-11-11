from tools import compare as c

HEADER = (
    "# Scenario matrix: {tier}\n\nRun on {when}. A cell is pass, fail, warn or unsupported.\n\n## Hosts\n\n"
    "| host | interface | RDMA devices | driver | kernel | RX queues | tune state |\n|---|---|---|---|---|---|---|\n"
)
CELLS = (
    "\n## Cells\n\n| scenario | backend | status | reason or selected backend | variables |\n|---|---|---|---|---|\n"
)


def matrix(tier: str, when: str, hosts: list[str], cells: list[str], tuning: list[str] | None = None) -> str:
    text = HEADER.format(tier=tier, when=when) + "\n".join(hosts) + "\n"
    if tuning is not None:
        text += (
            "\n## Node tuning\n\n| host | MTU | governor | adaptive rx/tx | rmem_default | netdev_max_backlog |\n|---|---|---|---|---|---|\n"
            + "\n".join(tuning)
            + "\n"
        )
    return text + CELLS + "\n".join(cells) + "\n\npass 1, fail 0, warn 0, unsupported 0.\n"


HOST_TUNED = "| node1 | enp8s0d1 | ibp8s0 | mlx4_core | 7.0.0-38-generic | 1 | tuned |"
HOST_DEFAULT = "| node1 | ens1f1np1 | rocep3s0f1 | mlx5_core | 7.0.0-38-generic | 20 | default |"
HOST_STOCK = "| node1 | ens1f1np1 | rocep3s0f1 | mlx5_core | 7.0.0-38-generic | 20 | stock |"
PASS = "| discover | auto | pass | RDMA |  |"
FAIL = "| discover | auto | fail | ansible-playbook exited 2 |  |"


def test_parse_reads_hosts_cells_and_the_date() -> None:
    parsed = c.parse(matrix("vm", "2026-10-11", [HOST_TUNED], [PASS]))
    assert parsed.when == "2026-10-11"
    assert parsed.hosts["node1"].rx_queues == 1 and parsed.hosts["node1"].tune_class == "tuned"
    assert parsed.cells == {"discover [auto]": "pass"}


def test_identical_matrices_compare_equal() -> None:
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]), matrix("vm", "b", [HOST_TUNED], [PASS]), {}, force=False
    )
    assert code == 0 and any("identical" in line for line in lines)


def test_a_cell_that_changed_status_is_listed() -> None:
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]), matrix("vm", "b", [HOST_TUNED], [FAIL]), {}, force=False
    )
    assert code == 1 and any("discover [auto]" in line and "pass" in line and "fail" in line for line in lines)


def test_stock_and_default_are_one_state() -> None:
    code, _ = c.compare(
        matrix("x", "a", [HOST_STOCK], [PASS]), matrix("x", "b", [HOST_DEFAULT], [PASS]), {}, force=False
    )
    assert code == 0


def test_differing_states_are_refused_unless_forced() -> None:
    before = matrix("x", "a", [HOST_STOCK], [PASS])
    after = matrix(
        "x", "b", [HOST_TUNED.replace("enp8s0d1 | ibp8s0 | mlx4_core", "ens1f1np1 | rocep3s0f1 | mlx5_core")], [PASS]
    )
    code, lines = c.compare(before, after, {}, force=False)
    assert code == 2 and any("node1" in line and "20" in line and "1" in line for line in lines)
    code, _ = c.compare(before, after, {}, force=True)
    assert code == 0


def test_the_tuning_facts_are_compared_when_both_carry_them() -> None:
    t1 = "| node1 | 1500 | schedutil | on/on | 212992 | 1000 |"
    t2 = "| node1 | 3000 | performance | off/off | 33554432 | 300000 |"
    code, lines = c.compare(
        matrix("x", "a", [HOST_TUNED], [PASS], [t1]), matrix("x", "b", [HOST_TUNED], [PASS], [t2]), {}, force=False
    )
    assert code == 2 and any("mtu" in line.lower() for line in lines)
    code, _ = c.compare(
        matrix("x", "a", [HOST_TUNED], [PASS]), matrix("x", "b", [HOST_TUNED], [PASS], [t2]), {}, force=False
    )
    assert code == 0, "a file without the table is compared on the columns both have"


def test_renamed_cells_are_mapped() -> None:
    before = matrix("vm", "a", [HOST_TUNED], ["| ack_pure: kernel-side ack | afxdp | pass | AF_XDP |  |"])
    after = matrix("vm", "b", [HOST_TUNED], ["| ack_kernel: kernel-side ack | afxdp | pass | AF_XDP |  |"])
    code, _ = c.compare(
        before, after, {"ack_pure: kernel-side ack [afxdp]": "ack_kernel: kernel-side ack [afxdp]"}, force=False
    )
    assert code == 0


def test_a_rename_of_an_unknown_cell_is_refused() -> None:
    # A typo would compare nothing and say "identical"
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]),
        matrix("vm", "b", [HOST_TUNED], [PASS]),
        {"ack_pur: x [afxdp]": "ack_kernel: x [afxdp]"},
        force=False,
    )
    assert code == 2 and any("ack_pur: x [afxdp]" in line for line in lines)


def test_a_file_without_the_state_columns_is_refused_by_name() -> None:
    # A file written without the node-state columns.
    old = (
        matrix("vm", "a", [HOST_TUNED], [PASS]).replace("| RX queues | tune state |", "|").replace("| 1 | tuned |", "|")
    )
    code, lines = c.compare(old, matrix("vm", "b", [HOST_TUNED], [PASS]), {}, force=False)
    assert code == 2 and any("node-state columns" in line for line in lines)


def test_a_cell_present_in_one_file_only_is_listed() -> None:
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]),
        matrix("vm", "b", [HOST_TUNED], [PASS, "| atomics | rdma | pass | RDMA |  |"]),
        {},
        force=False,
    )
    assert code == 1 and any("atomics [rdma]" in line and "(absent)" in line for line in lines)


def test_cmd_compare_exit_code(tmp_path, monkeypatch) -> None:
    import argparse

    from tools import cli

    a = tmp_path / "a.md"
    b = tmp_path / "b.md"
    a.write_text(matrix("vm", "a", [HOST_TUNED], [PASS]))
    b.write_text(matrix("vm", "b", [HOST_TUNED], [FAIL]))
    args = argparse.Namespace(before=str(a), after=str(b), rename=["discover [auto]=discover [auto]"], force=False)
    assert cli.cmd_compare(args) == 1


def test_an_unknown_state_is_refused_by_name() -> None:
    # A probe that could not read the state file must not compare blindly
    unknown = HOST_TUNED.replace("| 1 | tuned |", "| 1 | unknown |")
    code, lines = c.compare(matrix("vm", "a", [unknown], [PASS]), matrix("vm", "b", [unknown], [PASS]), {}, force=False)
    assert code == 2 and any("unknown" in line for line in lines)
    code, _ = c.compare(matrix("vm", "a", [unknown], [PASS]), matrix("vm", "b", [unknown], [PASS]), {}, force=True)
    assert code == 0


def test_a_zero_queue_count_is_an_old_probe_and_is_refused() -> None:
    old = HOST_TUNED.replace("| 1 | tuned |", "| 0 | tuned |")
    code, lines = c.compare(matrix("vm", "a", [old], [PASS]), matrix("vm", "b", [old], [PASS]), {}, force=False)
    assert code == 2 and any("RX queues" in line for line in lines)


def test_the_tuning_table_is_read_by_its_header_so_columns_may_grow() -> None:
    # Some files carry five tuning columns, others six: the shared columns are compared.
    five = "| host | MTU | governor | adaptive rx/tx | rmem_default | netdev_max_backlog |\n|---|---|---|---|---|---|\n| node1 | 3000 | performance | off/off | 33554432 | 300000 |\n"
    six = "| host | MTU | governor | adaptive rx/tx | rx-usecs/frames | rmem_default | netdev_max_backlog |\n|---|---|---|---|---|---|---|\n| node1 | 3000 | performance | off/off | 0/1 | 33554432 | 300000 |\n"
    before = matrix("x", "a", [HOST_TUNED], [PASS]).replace(CELLS, "\n## Node tuning\n\n" + five + CELLS)
    after = matrix("x", "b", [HOST_TUNED], [PASS]).replace(CELLS, "\n## Node tuning\n\n" + six + CELLS)
    code, _ = c.compare(before, after, {}, force=False)
    assert code == 0
    assert c.parse(after).hosts["node1"].tuning["rx-usecs/frames"] == "0/1"


# A change may add cells; `--new` declares them. A declared new cell that passes is not a difference, an
# undeclared one still is, and a declared one that did not pass is.
NEW_PASS = "| atomics, four in flight | rdma | pass | RDMA | inflight=true |"
NEW_FAIL = "| atomics, four in flight | rdma | fail | ansible-playbook exited 2 | inflight=true |"


def test_a_declared_new_cell_that_passes_is_not_a_difference() -> None:
    before = matrix("vm", "a", [HOST_TUNED], [PASS])
    after = matrix("vm", "b", [HOST_TUNED], [PASS, NEW_PASS])
    code, lines = c.compare(before, after, {}, force=False, new={"atomics, four in flight [rdma]"})
    assert code == 0 and "identical: 2 cells" in lines[-1]
    assert any("New cells (declared)" in line for line in lines) and any(
        "atomics, four in flight [rdma]" in line for line in lines
    )


def test_an_undeclared_new_cell_is_a_difference() -> None:
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]), matrix("vm", "b", [HOST_TUNED], [PASS, NEW_PASS]), {}, force=False
    )
    assert code == 1 and any("(absent)" in line and "atomics, four in flight [rdma]" in line for line in lines)


def test_a_declared_new_cell_that_fails_is_a_difference() -> None:
    code, _ = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]),
        matrix("vm", "b", [HOST_TUNED], [PASS, NEW_FAIL]),
        {},
        force=False,
        new={"atomics, four in flight [rdma]"},
    )
    assert code == 1


def test_a_declared_new_cell_present_before_is_refused() -> None:
    # A declaration that names a cell the earlier file already has is a typo of the same kind as a bad rename.
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]),
        matrix("vm", "b", [HOST_TUNED], [PASS]),
        {},
        force=False,
        new={"discover [auto]"},
    )
    assert code == 2 and any("discover [auto]" in line for line in lines)


def test_a_declared_new_cell_the_tier_does_not_support_is_listed_not_a_difference() -> None:
    # A tier's "unsupported" is its statement about itself, not a failed run.
    new_unsupported = "| registers, one-sided plane, killed replica | rdma | unsupported | node1's RDMA device rxe0 is soft-RoCE, the cell needs a hardware NIC |  |"
    code, lines = c.compare(
        matrix("vm", "a", [HOST_TUNED], [PASS]),
        matrix("vm", "b", [HOST_TUNED], [PASS, new_unsupported]),
        {},
        force=False,
        new={"registers, one-sided plane, killed replica [rdma]"},
    )
    assert code == 0 and any("unsupported" in line and "killed replica" in line for line in lines)
