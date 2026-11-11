"""The boot shield play.

It sets isolcpus=, nohz_full= and rcu_nocbs= for a core range through grub and reboots only when the boot line
changed. After the reboot it sets the workqueue cpumask and the RT runtime. `stock` restores, the state is recorded,
and `just shield` drives it."""

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
SHIELD = ROOT / "ansible" / "commpass" / "shield.yaml"
JUSTFILE = ROOT / "justfile"


def tasks(path: Path) -> list[dict[str, Any]]:
    loaded = yaml.safe_load(path.read_text())
    return cast(list[dict[str, Any]], loaded[0]["tasks"])


def body(t: dict[str, Any]) -> str:
    return "".join(
        str(t.get(k, ""))
        for k in (
            "command",
            "shell",
            "ansible.builtin.command",
            "ansible.builtin.shell",
            "copy",
            "ansible.builtin.copy",
        )
    )


def test_the_play_validates_the_range_or_stock():
    t = next(t for t in tasks(SHIELD) if "assert" in t or "ansible.builtin.assert" in t)
    assert "stock" in str(t) and "shield_cores" in str(t)


def test_the_play_edits_the_boot_line_with_the_four_words_and_rewrites_grub():
    text = SHIELD.read_text()
    for word in ("isolcpus=", "nohz_full=", "rcu_nocbs=", "rcu_nocb_poll"):
        assert word in text, word
    assert "/etc/default/grub" in text
    assert any("update-grub" in body(t) for t in tasks(SHIELD))


def test_the_reboot_waits_and_runs_only_when_the_boot_line_changed():
    reboot = next(t for t in tasks(SHIELD) if "reboot" in t or "ansible.builtin.reboot" in t)
    module = reboot.get("reboot") or reboot["ansible.builtin.reboot"]
    assert int(module["reboot_timeout"]) >= 300
    assert "changed" in str(reboot["when"])


def test_the_workqueue_mask_and_the_rt_runtime_follow_the_reboot_and_stock_restores_them():
    names = [str(t["name"]) for t in tasks(SHIELD)]
    reboot = next(i for i, n in enumerate(names) if "Reboot" in n)
    after = next(i for i, n in enumerate(names) if "workqueue" in n.lower() or "RT runtime" in n)
    assert reboot < after
    text = SHIELD.read_text()
    assert "/sys/devices/virtual/workqueue/cpumask" in text
    assert "kernel.sched_rt_runtime_us" in text
    assert "950000" in text, "the kernel's default RT runtime, restored by stock"


def test_the_play_records_its_state():
    t = next(t for t in tasks(SHIELD) if "/var/lib/commpass/shield-state" in body(t))
    assert "shield_cores" in body(t)


def test_just_shield_drives_the_play():
    text = JUSTFILE.read_text()
    line = next(hit for hit in text.splitlines() if hit.startswith("shield "))
    assert "shield.yaml" in line and "shield_cores=" in line


def test_the_boot_line_edits_are_addressed_to_the_default_line():
    # An operator's own isolcpus in GRUB_CMDLINE_LINUX (the line the play does not own) must survive stock.
    for t in tasks(SHIELD):
        b = body(t)
        if "sed -i" in b:
            assert "/^GRUB_CMDLINE_LINUX_DEFAULT=/" in b, t["name"]
