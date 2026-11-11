"""Parse a CloudLab experiment manifest XML into typed ManifestNode objects.

The manifest is the GENI RSpec returned by the portal after instantiation
(Experiment -> Manifest -> View XML). Each `<node>` carries:

  - `client_id`: the node name we set (`node1`, `node2`, ...)
  - `<hardware_type name=...>`: the cluster's hardware class
  - `<services><login ...>`: SSH gateway hostname + username
  - `<interface>`: each network interface, with its IP under `<ip>`
"""

from __future__ import annotations

import xml.etree.ElementTree as ET
from pathlib import Path

from .models import ManifestNode

# GENI RSpec namespaces declared by every CloudLab manifest.
_NS: dict[str, str] = {
    "geni": "http://www.geni.net/resources/rspec/3",
    "emulab": "http://www.protogeni.net/resources/rspec/ext/emulab/1",
}


def parse_manifest(manifest_path: str | Path) -> list[ManifestNode]:
    """Parse `manifest_path` and return a sorted list of ManifestNode."""
    tree = ET.parse(manifest_path)
    root = tree.getroot()

    nodes: list[ManifestNode] = []
    for node_elem in root.findall("geni:node", _NS):
        name = node_elem.get("client_id")
        if name is None:
            continue  # malformed entry; skip

        ht = node_elem.find("geni:hardware_type", _NS)
        hardware = ht.get("name") if ht is not None else None

        ssh_host: str | None = None
        ssh_users: list[str] = []
        services = node_elem.find("geni:services", _NS)
        if services is not None:
            # CloudLab lists every project member's SSH login. Collect
            # them all; tools.inventory.build_inventory picks one.
            for login in services.findall("geni:login", _NS):
                if ssh_host is None:
                    ssh_host = login.get("hostname")
                u = login.get("username")
                if u and u not in ssh_users:
                    ssh_users.append(u)

        experiment_ip: str | None = None
        interface_name: str | None = None
        for iface in node_elem.findall("geni:interface", _NS):
            ip_elem = iface.find("geni:ip", _NS)
            if ip_elem is not None:
                addr = ip_elem.get("address")
                if addr and addr.startswith("10."):
                    experiment_ip = addr
                    # CloudLab disambiguates interface client_ids in the
                    # manifest as "<node>:<profile-iface-name>".
                    # It does so even when the profile passed just the bare name to `addInterface()`.
                    # udev on the booted node renames the Linux device to the suffix only.
                    # So `Commpass::init(interface, ...)` wants the suffix.
                    raw = iface.get("client_id")
                    if raw:
                        prefix = f"{name}:"
                        interface_name = raw[len(prefix) :] if raw.startswith(prefix) else raw
                    break

        nodes.append(
            ManifestNode(
                name=name,
                ssh_host=ssh_host,
                ssh_users=ssh_users,
                experiment_ip=experiment_ip,
                interface_name=interface_name,
                hardware=hardware,
            )
        )

    nodes.sort(key=lambda n: n.name)
    return nodes
