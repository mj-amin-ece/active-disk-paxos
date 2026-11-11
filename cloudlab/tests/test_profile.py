import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PROFILE = ROOT / "cloudlab" / "profile.py"


def playbooks_named_by_the_startup_command() -> list[str]:
    # profile.py imports geni.portal at module level (it runs inside CloudLab's Python 2 runner), so the test
    # reads it as text. The ansible-playbook invocation ends with the playbook list on its own line.
    text = PROFILE.read_text()
    m = re.search(r'"\s*((?:[\w/.-]+\.yaml\s*)+)"\s*\)', text)
    assert m, "no ansible-playbook playbook list found in profile.py"
    return m.group(1).split()


def test_startup_command_names_playbooks_that_exist():
    # The plays live under ansible/commpass/: a startup command that names ansible/prepare.yaml finds no play.
    names = playbooks_named_by_the_startup_command()
    assert names, "the startup command runs no playbook"
    for name in names:
        assert (ROOT / "ansible" / name).is_file(), f"{name} does not exist under ansible/ (cd /local/commpass/ansible)"


def test_startup_command_runs_prepare_then_bootstrap():
    assert playbooks_named_by_the_startup_command() == ["commpass/prepare.yaml", "commpass/bootstrap.yaml"]


STOCK_IMAGE = "urn:publicid:IDN+emulab.net+image+emulab-ops//UBUNTU24-64-STD"


def test_the_profile_defaults_to_the_stock_image():
    """The default image is the stock Ubuntu 24.04, which every cluster has; the custom swarm-kv image is bound to
    one cluster and stays a choice."""
    text = PROFILE.read_text()
    m = re.search(r'"os_image",\s*"Disk image URN",\s*portal\.ParameterType\.STRING,\s*"([^"]+)"', text)
    assert m, "the os_image parameter's default was not found"
    assert m.group(1) == STOCK_IMAGE
