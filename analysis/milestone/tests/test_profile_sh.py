"""The profile script: one sweep point run with `perf record` on the active nodes.

It runs on the tree (the `profile` build) or on the tag of the paper deployed beside it. `--dry-run` prints the
invocation of the play."""

import subprocess
from pathlib import Path

PROFILE = Path(__file__).resolve().parents[1] / "profile.sh"


def dry(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(PROFILE), "--dry-run", *args],
        capture_output=True,
        text=True,
        env={"PATH": "/usr/bin:/bin", "COMMPASS_CLOUDLAB_USER": "x"},
        check=False,
    )


def test_a_point_on_the_tree_runs_the_profile_build_and_attaches_inside_the_load(tmp_path: Path) -> None:
    r = dry("r320-cleanup-9", "dsm-rdma_onesided-n3-1w1r", "tree", str(tmp_path))
    assert r.returncode == 0, r.stderr
    out = r.stdout
    assert "commpass/dsm.yaml" in out
    assert (
        '"backend": "rdma", "dsm_mode": "onesided", "node_count": "3", "writers": "1", "readers": "1", "ops": "3000000", "run_timeout": "60"'
        in out
    ), "the load raised to three million operations so every role is still loading when the record ends"
    assert '"build_preset": "profile"' in out, (
        "the extra variables as JSON: a key=value with spaces is split by ansible"
    )
    assert "perf record -g -F 4000 -p" in out and "sleep 8" in out, (
        "attached to the running program for the load's window, on the tree as on the tag"
    )
    assert f"results_file={tmp_path}/dsm-rdma_onesided-n3-1w1r.tree.json" in out


def test_a_point_on_the_tag_runs_the_tags_play_in_the_tags_tree(tmp_path: Path) -> None:
    r = dry("r320-cleanup-9", "dsm-rdma_message-n9-1w1r", "tag", str(tmp_path))
    assert r.returncode == 0, r.stderr
    out = r.stdout
    assert "/tmp/commpass-paper/ansible" in out and '"base_dir": "/local/commpass-paper"' in out
    assert '"build_preset": "release"' in out, (
        "the tag has no profile build: its release binary carries the symbol table"
    )
    assert f"results_file={tmp_path}/dsm-rdma_message-n9-1w1r.tag.json" in out


def test_an_unknown_point_or_tree_is_refused_by_name(tmp_path: Path) -> None:
    r = dry("r320-cleanup-9", "dsm-rdma_onesided-n4-1w1r", "tree", str(tmp_path))
    assert r.returncode == 2 and "unknown point" in r.stderr
    r = dry("r320-cleanup-9", "dsm-rdma_onesided-n3-1w1r", "elsewhere", str(tmp_path))
    assert r.returncode == 2 and "tree or tag" in r.stderr


def test_a_vr_point_profiles_the_primary_and_the_client(tmp_path: Path) -> None:
    r = dry("--figure", "vr", "r320-cleanup-9", "vr-rdma-f1-l1", "tree", str(tmp_path))
    assert r.returncode == 0, r.stderr
    out = r.stdout
    assert "commpass/vr.yaml" in out and '"backend": "rdma"' in out and '"load": "1"' in out
    assert "pgrep -x vr" in out, "the program profiled is vr"
    assert "the primary and the client" in out, "the hosts recorded: the first replica and the first client node"


def test_a_stale_profile_binary_is_refused_by_name() -> None:
    # The profile build is refreshed only by a build with build_preset=profile. A run on a binary older than the
    # sources of the tree measures another tree.
    text = PROFILE.read_text()
    assert "-newer" in text and "older than the tree" in text and "build_preset=profile" in text


def test_the_outdir_is_made_absolute_and_a_failed_run_exits_nonzero() -> None:
    # A relative outdir would scatter the outputs over the directories the plays and the fetches run from.
    # A failed play or an empty record must not exit 0.
    text = PROFILE.read_text()
    assert 'OUT=$(realpath -m "$4")' in text
    assert "play_rc" in text and 'if [ "$play_rc" -ne 0 ] || [ "$reports" -eq 0 ]; then exit 1; fi' in text
    assert 'grep -lE "^# Samples:"' in text, "a report that is perf's error text does not count"
    assert "tag-check" in text, "the tag's play is checked for the point's variables on the tag path too"
