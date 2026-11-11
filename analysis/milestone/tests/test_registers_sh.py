"""The switches of the node sweep.

`--series rdma` runs the two RDMA series alone. `--tree tag` runs the paper's tag deployed beside the tree,
through the tag's own plays (a worktree of the tag). Every point variable is checked against what the tag's play
declares. `--ipoib` runs the RDMA series over the IPoIB plane."""

from pathlib import Path

FIG = Path(__file__).resolve().parents[1] / "figures"
REGISTERS = FIG / "registers.sh"
TAG = FIG / "tag.sh"


def test_the_sweep_takes_a_series_filter_and_a_tree() -> None:
    text = REGISTERS.read_text()
    assert "--series" in text and "--tree" in text, "the switches"
    assert "points dsm" in text and "undeclared" in text, (
        "the tag's play is checked for every point variable (figures.py tag-check)"
    )
    assert "/tmp/commpass-paper/ansible" in text and "base_dir=/local/commpass-paper" in text, (
        "the tag's plays run from its worktree against its tree on the nodes"
    )


def test_the_tags_worktree_is_made_from_the_tag_and_its_tree_checked_on_the_nodes() -> None:
    text = TAG.read_text()
    assert "worktree add /tmp/commpass-paper paper-2026-09" in text
    assert "/local/commpass-paper" in text and "stat" in text, "the tag's tree on the nodes is checked before a run"


def test_the_sweep_can_run_the_rdma_series_over_the_ipoib_plane() -> None:
    text = REGISTERS.read_text()
    assert "--ipoib" in text and "use_ipoib=true" in text, (
        "the switch that names the InfiniBand fabric for the RDMA series (offload readiness, phase 4)"
    )
    assert text.index("--ipoib") < text.index("source "), "the switch is parsed before the shared shell runs a point"


def test_the_tags_sweep_over_ipoib_takes_the_tiers_subnet() -> None:
    text = REGISTERS.read_text()
    assert "ipoib_subnet=$subnet" in text and "ip -br addr show ibp8s0" in text, (
        "the tag's play fixes its own IPoIB subnet (10.10.99) above the inventory's: the tier's is read off node1's IPoIB address and passed as an extra variable"
    )
