"""The SSH login an inventory is written with: `inventory._pick_ansible_user`.

A manifest lists the logins CloudLab created on the nodes. The person who drives the cluster names their own with
`--ansible-user` or `$COMMPASS_CLOUDLAB_USER`. A manifest someone else made may not list it, and the tool must not
answer with another person's login.
"""

from __future__ import annotations

import pytest
from tools.inventory import _pick_ansible_user


@pytest.fixture(autouse=True)
def _no_local_user(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv("COMMPASS_CLOUDLAB_USER", raising=False)
    monkeypatch.setenv("USER", "someone-local")


def test_the_explicit_login_wins() -> None:
    assert _pick_ansible_user(["alice", "bob"], "bob") == "bob"


def test_the_environment_login_is_taken_when_the_manifest_lists_it(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("COMMPASS_CLOUDLAB_USER", "bob")
    assert _pick_ansible_user(["alice", "bob"], None) == "bob"


def test_the_local_user_is_taken_when_the_manifest_lists_it(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("USER", "alice")
    assert _pick_ansible_user(["alice", "bob"], None) == "alice"


def test_a_single_login_is_taken() -> None:
    assert _pick_ansible_user(["alice"], None) == "alice"


def test_the_environment_login_is_kept_when_the_manifest_does_not_list_it(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """A group member gets the manifest of an experiment an instructor created. The login they named is theirs: the
    tool keeps it and says the manifest does not list it. Another person's login would only fail later, at SSH."""
    monkeypatch.setenv("COMMPASS_CLOUDLAB_USER", "carol")
    assert _pick_ansible_user(["alice", "bob"], None) == "carol"
    warning = capsys.readouterr().err
    assert "carol" in warning and "not in the manifest" in warning


def test_without_any_named_login_the_first_of_several_is_taken_with_a_warning(
    capsys: pytest.CaptureFixture[str],
) -> None:
    assert _pick_ansible_user(["bob", "alice"], None) == "alice"
    assert "multiple SSH users" in capsys.readouterr().err
