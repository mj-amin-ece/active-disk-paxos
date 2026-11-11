"""The registers' head-to-head play: its IPoIB plane is the one `just rdma` brings up."""

from pathlib import Path
from typing import Any, cast

import yaml

ROOT = Path(__file__).resolve().parents[2]
COMMPASS = ROOT / "ansible" / "commpass"


def play_vars(name: str) -> dict[str, Any]:
    return cast(dict[str, Any], yaml.safe_load((COMMPASS / name).read_text())[0]["vars"])


def test_the_head_to_head_derives_its_ipoib_subnet_as_the_rdma_play_does():
    """The play derives its IPoIB subnet from the inventory's name, as rdma.yaml and dsm.yaml do. A subnet fixed at
    10.10.99 collides with another experiment on the shared fabric. It also fails the plane's assertion
    (`ibp8s0 does not bear 10.10.99.1/24`), because `just rdma` brings the plane up at the derived subnet."""
    ycsb, rdma, dsm = play_vars("abd_ycsb.yaml"), play_vars("rdma.yaml"), play_vars("dsm.yaml")
    for key in ("ipoib_iface", "ipoib_experiment", "ipoib_digest", "ipoib_subnet"):
        assert ycsb.get(key) == rdma.get(key) == dsm.get(key), f"{key}: the three plays name one plane"
    assert 'ipoib_subnet: "10.10.99"' not in (COMMPASS / "abd_ycsb.yaml").read_text(), (
        "no fixed subnet left as a value (the comments keep the collision's history)"
    )
