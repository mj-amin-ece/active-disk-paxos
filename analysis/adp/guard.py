#!/usr/bin/env python3
"""Run a campaign on a CloudLab preset until every point is done, recovering from node resets.

Usage: `guard.py <preset> [--tune] [--attempts N] -- <the arguments of campaign.py run <preset>>`.

Each attempt waits until every node of the inventory answers and stops the leftover runs. It then applies
`just tune <preset>` (with `--tune`, for a tuned tier such as the r320) and `just rdma <preset>` (when the campaign
has `--ipoib`). Last it runs the campaign, which skips the points already written. Neither recipe survives a reboot. A
result written after a node booted during the attempt was therefore measured on an untuned node. The guard moves it
to `.matrix/adp-guard/set-aside/`, and the next attempt runs the point again. The guard stops when an attempt
completes every point with no node booting, after `--attempts` attempts, or when a node stays down for 30 minutes.

The SSH connections of the plays get keepalives (ansible.cfg's `ssh_args` plus `ServerAliveInterval`). A connection
over a network that went away then fails in a minute, and so does its point, which the next attempt runs again.
Without them a play waits on it for hours. The logs go to `.matrix/adp-guard/`, which git ignores. The guard's own
SSH user is the inventory's `ansible_user`, else `COMMPASS_CLOUDLAB_USER`. Before the first attempt, a dry run of the
campaign checks its arguments: a campaign that refuses them stops the guard before any recipe runs.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
STATE = ROOT / ".matrix" / "adp-guard"
DOWN_LIMIT_S = 1800
POLL_S = 30
SSH_ARGS = (
    "-o ControlMaster=auto -o ControlPersist=60s -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no"
    " -o ServerAliveInterval=15 -o ServerAliveCountMax=4"
)


class Guard:
    """One preset's hosts, its logs, and the directory of the campaign's result files."""

    def __init__(self, preset: str, out: Path) -> None:
        self.preset = preset
        self.out = out
        inventory = (ROOT / "ansible" / "inventories" / f"{preset}.yaml").read_text()
        self.hosts = re.findall(r"ansible_host:\s*(\S+)", inventory)
        users = re.findall(r"ansible_user:\s*(\S+)", inventory)
        self.user = users[0] if users else os.environ.get("COMMPASS_CLOUDLAB_USER", "")
        stamp = time.strftime("%Y%m%d-%H%M%S")
        STATE.mkdir(parents=True, exist_ok=True)
        self.log_file = STATE / f"{preset}-{stamp}.log"
        self.output = STATE / f"{preset}-{stamp}-runs.log"

    def log(self, message: str) -> None:
        line = f"[{time.strftime('%H:%M:%S')}] {message}"
        print(line, flush=True)
        with self.log_file.open("a") as handle:
            handle.write(line + "\n")

    def ssh(self, host: str, command: str, timeout: int = 30) -> subprocess.CompletedProcess[str] | None:
        """Run one command on a host; None when it does not answer in time."""
        target = f"{self.user}@{host}" if self.user else host
        options = ["-n", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "ServerAliveInterval=10"]
        options += ["-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR"]
        try:
            return subprocess.run(
                ["ssh", *options, target, command], capture_output=True, text=True, timeout=timeout, check=False
            )
        except subprocess.TimeoutExpired:
            return None

    def boot_times(self) -> dict[str, int | None]:
        """Each host's boot as a Unix time, None for a host that does not answer."""
        times: dict[str, int | None] = {}
        for host in self.hosts:
            result = self.ssh(host, 'date -d "$(uptime -s)" +%s')
            answered = result is not None and result.returncode == 0 and result.stdout.strip().isdigit()
            times[host] = int(result.stdout.strip()) if answered else None
        return times

    def wait_for_all(self) -> bool:
        """Wait until every host answers; False after DOWN_LIMIT_S seconds."""
        deadline = time.time() + DOWN_LIMIT_S
        while time.time() < deadline:
            down = [host for host, boot in self.boot_times().items() if boot is None]
            if not down:
                return True
            self.log(f"waiting for {' '.join(down)}")
            time.sleep(POLL_S)
        return False

    def set_aside_since(self, since: float) -> bool:
        """Move aside every result written after a host booted later than `since`; whether one did."""
        booted = False
        for host, boot in self.boot_times().items():
            if boot is None or boot <= since:
                continue
            booted = True
            self.log(f"{host} booted at {time.strftime('%H:%M:%S', time.localtime(boot))}")
            # One directory per set-aside, so that a point set aside again does not land inside its older copy.
            target = STATE / "set-aside" / self.out.name / f"{time.strftime('%Y%m%d-%H%M%S')}-{host.split('.')[0]}"
            target.mkdir(parents=True, exist_ok=True)
            for result in sorted(self.out.glob("*.json")):
                if result.stat().st_mtime < boot:
                    continue
                shutil.move(str(result), target / result.name)
                dumps = self.out / result.stem
                if dumps.is_dir():
                    shutil.move(str(dumps), target / result.stem)
                self.log(f"set aside {result.stem}: written after {host} booted")
        return booted

    def run(self, command: list[str]) -> int:
        """Run one command from the repository's root, its output appended to the runs log."""
        with self.output.open("a") as handle:
            handle.write(f"\n### {time.strftime('%H:%M:%S')} {' '.join(command)}\n")
            handle.flush()
            return subprocess.run(command, cwd=ROOT, stdout=handle, stderr=subprocess.STDOUT, check=False).returncode

    def prepare(self, recipes: list[str]) -> bool:
        """Stop the leftover runs, then apply each recipe, retried once after a minute."""
        for host in self.hosts:
            self.ssh(host, "sudo pkill -f '[/]examples/'; sleep 1; sudo pkill -9 -f '[/]examples/'; true", timeout=40)
        for recipe in recipes:
            if self.run(["just", recipe, self.preset]) != 0:
                self.log(f"just {recipe} failed, retrying in 60 s")
                time.sleep(60)
                if self.run(["just", recipe, self.preset]) != 0:
                    self.log(f"just {recipe} failed twice")
                    return False
        return True


def absolute_out(campaign: list[str], preset: str) -> tuple[list[str], Path]:
    """The campaign's arguments with `--out` made absolute, and that directory.

    The campaign runs from the root of the repository, so a relative `--out` is relative to that root, wherever the
    guard was started. Both `--out DIR` and `--out=DIR` are accepted; without either, the campaign's default directory.
    """
    words = list(campaign)
    for index, word in enumerate(words):
        if word == "--out" and index + 1 < len(words):
            out = (ROOT / words[index + 1]).resolve()
            words[index + 1] = str(out)
            return words, out
        if word.startswith("--out="):
            out = (ROOT / word.removeprefix("--out=")).resolve()
            words[index] = f"--out={out}"
            return words, out
    return words, ROOT / "results" / "adp" / preset


def main() -> int:
    """Parse the guard's own arguments, then run the attempts."""
    argv = sys.argv[1:]
    split = argv.index("--") if "--" in argv else len(argv)
    own, campaign = argv[:split], argv[split + 1 :]
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("preset")
    parser.add_argument("--tune", action="store_true", help="apply `just tune <preset>` before every attempt")
    parser.add_argument("--attempts", type=int, default=8)
    args = parser.parse_args(own)
    campaign, out = absolute_out(campaign, args.preset)
    recipes = (["tune"] if args.tune else []) + (["rdma"] if "--ipoib" in campaign else [])
    os.environ["ANSIBLE_SSH_ARGS"] = SSH_ARGS
    guard = Guard(args.preset, out)
    guard.log(f"{args.preset}: {len(guard.hosts)} hosts, recipes {recipes}, campaign {' '.join(campaign)}")
    check = subprocess.run(
        [sys.executable, "analysis/adp/campaign.py", "run", args.preset, *campaign, "--dry-run"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=False,
    )
    if check.returncode != 0:
        guard.log(f"the campaign refuses its arguments: {check.stderr.strip().splitlines()[-1:]}")
        return 4

    previous = None
    for attempt in range(1, args.attempts + 1):
        if not guard.wait_for_all():
            guard.log(f"a host stayed down for {DOWN_LIMIT_S // 60} minutes: stopping")
            return 2
        if previous is not None:
            guard.set_aside_since(previous)
        start = time.time()
        guard.log(f"attempt {attempt}: preparing")
        if not guard.prepare(recipes):
            return 3
        if any(boot is None or boot > start for boot in guard.boot_times().values()):
            guard.log("a host went down while preparing")
            previous = start
            continue

        guard.log(f"attempt {attempt}: campaign")
        code = guard.run([sys.executable, "analysis/adp/campaign.py", "run", args.preset, *campaign])
        booted = guard.set_aside_since(start)
        count = len(list(guard.out.glob("*.json")))
        guard.log(f"attempt {attempt}: campaign rc {code}, {count} result files, a host booted: {booted}")
        if code == 0 and not booted:
            return 0
        previous = start
    guard.log("out of attempts")
    return 1


if __name__ == "__main__":
    sys.exit(main())
