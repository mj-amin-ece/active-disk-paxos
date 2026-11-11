"""The subnet of the IPoIB plane is the experiment's own.

Every play that addresses the plane derives it from the inventory's name, overridable from the inventory's vars.
Two experiments on one InfiniBand fabric therefore never share 10.10.99.x. On a shared subnet (seen on the apt
cluster) a ping is answered by a stranger and no datagram reaches the peer."""

import hashlib
import re
from pathlib import Path

import yaml

ROOT = Path(__file__).resolve().parents[2]
PLAYS = ["rdma.yaml", "dsm.yaml", "load.yaml"]


def _vars_of(play: str) -> dict:
    doc = yaml.safe_load((ROOT / "ansible" / "commpass" / play).read_text())
    return next(p for p in doc if "vars" in p and "ipoib_subnet" in p["vars"])["vars"]


def subnet_of(experiment: str) -> str:
    """What the plays compute: 10.<64 + sha1[:4] % 64>.<sha1[4:8] % 256>."""
    d = hashlib.sha1(experiment.encode()).hexdigest()
    return f"10.{64 + int(d[:4], 16) % 64}.{int(d[4:8], 16) % 256}"


def test_every_play_derives_the_subnet_from_the_inventory_and_takes_an_override():
    for play in PLAYS:
        v = _vars_of(play)
        assert "inventory_file" in v["ipoib_experiment"] and "basename" in v["ipoib_experiment"], play
        assert v["ipoib_digest"] == "{{ ipoib_experiment | hash('sha1') }}", play
        assert v["ipoib_subnet"].startswith("{{ ipoib_plane_subnet | default("), play
        assert "64 + (ipoib_digest[:4] | int(base=16)) % 64" in v["ipoib_subnet"], play
        assert "(ipoib_digest[4:8] | int(base=16)) % 256" in v["ipoib_subnet"], play
        assert "10.10.99" not in v["ipoib_subnet"], play


def test_the_three_plays_agree_on_the_expression():
    expressions = {play: _vars_of(play)["ipoib_subnet"] for play in PLAYS}
    assert len(set(expressions.values())) == 1, expressions


def test_the_subnet_is_private_stable_and_distinct_per_experiment():
    a, b = subnet_of("r320-cleanup-9"), subnet_of("sm-r320-9")
    assert a != b
    for s in (a, b):
        o = [int(x) for x in s.split(".")]
        assert o[0] == 10 and 64 <= o[1] < 128 and 0 <= o[2] < 256
    assert subnet_of("r320-cleanup-9") == a  # stable
    assert re.fullmatch(r"10\.\d+\.\d+", a)


def test_the_bring_up_leaves_the_plane_the_netdevs_only_address():
    """The library takes the first IPv4 of the netdev as the address of this process. An address of an earlier subnet
    left beside the plane's would make every program name itself by the old one and find no peer-list entry."""
    doc = yaml.safe_load((ROOT / "ansible" / "commpass" / "rdma.yaml").read_text())
    tasks = [t for p in doc for t in p.get("tasks", [])]
    assign = next(t for t in tasks if t["name"].startswith("Assign IPoIB address"))
    assert "ip addr del" in assign["shell"] and "ip addr add" in assign["shell"]
