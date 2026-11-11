"""AGENTS.md's layout block and canonical map name the tree as it is."""

import re
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
AGENTS = REPO / "AGENTS.md"
IGNORED = {"build", "site", "external", "local.just"}  # generated or a developer's own: git ignores them
FENCE = "`" * 3


def section(title: str) -> str:
    text = AGENTS.read_text()
    start = text.index(f"## {title}")
    end = text.find("\n## ", start + 1)
    return text[start : end if end > 0 else None]


def layout_names() -> set[str]:
    block = re.search(FENCE + r"\n(.*?)" + FENCE, section("Repository layout"), re.S)
    assert block, "no fenced layout block"
    return {line.split()[0].rstrip("/") for line in block.group(1).splitlines() if line.strip()}


def test_the_layout_block_names_every_top_level_entry():
    # A top-level entry the block omits (cloudlab/, ansible/, the justfile) is invisible to an agent reading it.
    # The block names docs/internal, so an entry is matched on the first component.
    names = layout_names()
    heads = {n.split("/")[0] for n in names}
    for entry in sorted(REPO.iterdir()):
        if entry.name.startswith(".") and entry.name != ".github":
            continue
        if entry.name in IGNORED or entry.name.endswith((".md", ".yml", ".json", ".txt", ".cmake", ".sh")):
            continue
        assert entry.name in heads, f"{entry.name} is not in AGENTS.md's layout block"
    for named in ("cloudlab", "ansible", "justfile", "cmake", "tools", ".github"):
        assert named in heads, named


def test_every_layout_entry_exists():
    for name in layout_names():
        if "*" in name:
            continue
        assert (REPO / name).exists(), f"AGENTS.md's layout names {name}, which does not exist"


def test_every_canonical_doc_exists():
    rows = [
        line
        for line in section("Canonical docs map").splitlines()
        if line.startswith("| ") and not line.startswith("| Topic") and "---" not in line
    ]
    assert rows
    for row in rows:
        for target in re.findall(r"\]\(([^)#]+)", row):
            assert (REPO / target).exists(), f"{target} (a canonical doc of AGENTS.md's map) does not exist"


def test_the_map_has_a_row_for_the_tooling():
    text = section("Canonical docs map")
    for canonical in (
        "cloudlab/README.md",
        "ansible/README.md",
        "analysis/layering/README.md",
        "analysis/docs/README.md",
        "analysis/exceptions/README.md",
        "docs/internal/getting-started/test-vm.md",
    ):
        assert canonical in text, f"no map row points at {canonical}"
    assert "Pure (XDP) actions" not in text, "the row keeps the retired word; the page is kernel-actions.md"
    assert "include/xdp/mode.h" not in text and "attach_mode.h" in text


def test_the_map_has_a_row_for_the_walk_throughs():
    """Readability's phases 2 and 3: each walk-through (the backends, the loop, the register engine) is a page of its own,
    with a map row that names it."""
    text = section("Canonical docs map")
    for page in ("backends-walkthrough", "loop-walkthrough", "engine-walkthrough"):
        assert f"docs/internal/internals/{page}.md" in text, f"no map row points at the {page} page"


def test_the_map_has_a_row_for_the_message_path_and_adding_a_backend():
    """The path of a message through the layers and the procedure for a new backend are pages of their own.

    Each has a map row.
    """
    text = section("Canonical docs map")
    for page in ("message-path", "adding-a-backend"):
        assert f"docs/internal/internals/{page}.md" in text, f"no map row points at the {page} page"
        assert (REPO / "docs" / "internal" / "internals" / f"{page}.md").is_file(), f"{page}.md does not exist"
