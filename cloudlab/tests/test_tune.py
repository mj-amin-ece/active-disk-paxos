"""The NIC tuning is one role, included by the commpass play and the Electrode play."""

import shutil
import subprocess
from pathlib import Path
from typing import Any, cast

import pytest
import yaml

ROOT = Path(__file__).resolve().parents[2]
ANSIBLE = ROOT / "ansible"
ROLE = ANSIBLE / "roles" / "nic_tuning" / "tasks"
TUNE = ANSIBLE / "commpass" / "tune.yaml"
ELECTRODE = ANSIBLE / "electrode" / "configure.yaml"


def tasks(path: Path) -> list[dict[str, Any]]:
    loaded = yaml.safe_load(path.read_text())
    return cast(
        list[dict[str, Any]], loaded[0]["tasks"] if isinstance(loaded, list) and "tasks" in loaded[0] else loaded
    )


def names(path: Path) -> list[str]:
    return [str(t["name"]) for t in tasks(path)]


def body(t: dict[str, Any]) -> str:
    """The command a task runs, whichever module spelling it uses."""
    return "".join(str(t.get(k, "")) for k in ("command", "shell", "ansible.builtin.command", "ansible.builtin.shell"))


def includes_of(path: Path) -> list[dict[str, Any]]:
    return [t for t in tasks(path) if "include_role" in t or "ansible.builtin.include_role" in t]


def test_both_plays_include_the_role_with_the_interface():
    for play in (TUNE, ELECTRODE):
        incs = includes_of(play)
        assert incs, f"{play.name} does not include the role"
        for inc in incs:
            role = inc.get("include_role") or inc["ansible.builtin.include_role"]
            assert role["name"] == "nic_tuning"
            assert "nic_tuning_iface" in inc["vars"], f"{play.name}: the include passes no interface"


def test_neither_play_tunes_by_hand():
    for play in (TUNE, ELECTRODE):
        body = play.read_text()
        for command in ("ethtool -L", "ethtool -C", "sysctl -w", "scaling_governor", "smp_affinity_list"):
            assert command not in body, f"{play.name} still runs {command!r} itself"


def test_electrode_keeps_its_client_multi_queue():
    # Electrode's client runs one thread per logical client: it stays spread, the replicas single.
    queues = {str(inc["when"]): inc["vars"]["nic_tuning_queues"] for inc in includes_of(ELECTRODE)}
    assert queues == {"inventory_hostname in replica_hosts": "single", "inventory_hostname == client_host": "spread"}


def test_the_role_records_the_stock_state_before_touching_it():
    n = names(ROLE / "main.yaml")
    record = next(i for i, x in enumerate(n) if "Record the stock state" in x)
    tuned = next(i for i, x in enumerate(n) if "Apply the tuned state" in x)
    assert record < tuned
    assert tasks(ROLE / "main.yaml")[record]["when"] == "nic_tuning_state == 'tuned'"
    assert "creates" in str(tasks(ROLE / "record.yaml")[0])


def test_the_role_refuses_default_without_a_record():
    t = next(t for t in tasks(ROLE / "main.yaml") if "Refuse to restore without a record" in t["name"])
    assert t["when"] == "nic_tuning_state == 'default'"
    assert "{{ nic_tuning_record }}" in str(t)


def test_the_role_restores_from_the_record_including_queues():
    body = (ROLE / "default.yaml").read_text()
    for restored in (
        "combined {{ nic_tuning_stock.combined }}",
        "rx {{ nic_tuning_stock.rx }} tx {{ nic_tuning_stock.tx }}",
        "mtu {{ nic_tuning_stock.mtu }}",
        "rmem_max={{ nic_tuning_stock.rmem_max }}",
    ):
        assert restored in body, restored
    for constant in ("212992", 'combined "$MAX"', "schedutil >"):
        assert constant not in body, constant


def test_the_channel_and_coalescing_tasks_tolerate_a_nic_without_them():
    # virtio_net has no channel or coalescing information; ethtool's error must not abort the play.
    seen = 0
    for file in ("tuned.yaml", "default.yaml"):
        for t in tasks(ROLE / file):
            if "ethtool -L" in body(t) or "ethtool -C" in body(t):
                seen += 1
                assert t.get("failed_when") is False, f"{file}: {t['name']} aborts on an ethtool error"
    assert seen >= 6, (
        "the ethtool tasks were not found: the test matched nothing (the final review of phase 4 found the first version vacuous)"
    )


def test_the_role_writes_its_state_file():
    assert "nic_tuning_state_file" in (ROLE / "main.yaml").read_text()


@pytest.mark.skipif(shutil.which("ansible-playbook") is None, reason="ansible-playbook not on PATH")
@pytest.mark.parametrize("play", ["commpass/tune.yaml", "electrode/configure.yaml"])
def test_the_plays_pass_a_syntax_check_with_the_role(play: str):
    r = subprocess.run(
        ["ansible-playbook", "--syntax-check", "-i", "localhost,", play],
        cwd=ANSIBLE,
        capture_output=True,
        text=True,
        check=False,
    )
    assert r.returncode == 0, r.stderr


def test_coalescing_is_set_in_two_steps_and_restored_from_the_recorded_fields_only():
    # One `ethtool -C` with every parameter is rejected whole by a NIC that lacks one of them (mlx4 has no
    # adaptive-rx, virtio_net no adaptive-tx). Nothing is applied then, and the "tuned" state keeps its coalescing.
    # The usecs/frames go first, the adaptive switches separately. The restore sends only the fields the
    # record holds as reported ("n/a" is not a value).
    tuned = [t for t in tasks(ROLE / "tuned.yaml") if "ethtool -C" in body(t)]
    assert len(tuned) == 2
    assert "rx-usecs 0" in str(tuned[0]) and "adaptive" not in str(tuned[0])
    assert "adaptive-rx off" in str(tuned[1]) and "rx-usecs" not in str(tuned[1])
    restore = [t for t in tasks(ROLE / "default.yaml") if "ethtool -C" in body(t)]
    assert len(restore) == 2 and all("n/a" in str(t["when"]) for t in restore)


def test_the_record_keeps_the_coalescing_fields_as_the_nic_reported_them():
    body = (ROLE / "record.yaml").read_text()
    for field in ("rx_usecs", "rx_frames", "tx_usecs", "tx_frames"):
        assert f'"{field}": "$(' in body, (
            f"{field} must be recorded as the string ethtool printed (n/a included), not forced to a number"
        )


def test_the_tune_play_takes_stock_as_the_shield_plays_word_for_the_restore():
    """`just shield <tier> stock` restores the boot line and `just tune <tier> default` the recorded state of the
    NIC: two words for one meaning. The validation of the tune play would refuse a chain that passes it `stock`,
    and the campaign that follows would run on tuned NICs. The play takes `stock` as `default`."""
    check = next(t for t in tasks(TUNE) if str(t["name"]).startswith("Validate nic_tuning"))
    that = str((check.get("assert") or check["ansible.builtin.assert"])["that"])
    assert "'stock'" in that and "'default'" in that and "'tuned'" in that, that
    inc = includes_of(TUNE)[0]
    state = str(inc["vars"]["nic_tuning_state"])
    assert "'default' if nic_tuning == 'stock'" in state, "the role sees default for stock"
