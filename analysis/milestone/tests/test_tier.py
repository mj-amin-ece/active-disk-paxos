"""The argument handling of the tier script.

The workspace path is made absolute before the script changes directory, and the identity of the before tree is
checked. The script needs a tier to run, so the pins are on its text."""

from pathlib import Path

TIER = Path(__file__).resolve().parents[1] / "tier.sh"


def test_the_workspace_is_resolved_before_the_cd():
    text = TIER.read_text()
    resolve = text.index('W=$(realpath -m "$3")')
    assert resolve < text.index('cd "$R"'), (
        "the workspace must be absolute before the script leaves the caller's directory"
    )


def test_the_before_tree_is_checked_to_be_at_the_ref():
    text = TIER.read_text()
    assert 'rev-parse --verify "$BEFORE^{commit}"' in text and "is not at" in text, (
        "the before tree's identity is unchecked"
    )
