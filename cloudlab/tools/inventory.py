"""Build an Ansible inventory from a parsed manifest + a validated preset.

The output is the flat `all: hosts: ... vars: ...` shape that
`ansible-playbook -i inventories/<name>.yaml` consumes.
"""

from __future__ import annotations

import os
import sys
from collections.abc import Iterable

from .models import (
    Inventory,
    InventoryHost,
    InventoryVars,
    ManifestNode,
    Preset,
)


def _pick_ansible_user(candidates: list[str], explicit: str | None) -> str:
    """Choose one SSH login from the candidates the manifest lists.

    Precedence:
      1. The explicit `--ansible-user` CLI flag.
      2. `$COMMPASS_CLOUDLAB_USER` environment variable. It is the caller's own login, so it is kept when
         the manifest does not list it (a manifest someone else made), with a warning.
      3. `$USER` (the local Unix username), if present in the list.
      4. The single candidate, if there's exactly one.
      5. Sorted-first candidate, with a stderr warning.
    """
    if explicit:
        if explicit not in candidates:
            print(
                f"warning: --ansible-user {explicit!r} is not in the manifest's "
                f"login list {candidates!r}; using it anyway",
                file=sys.stderr,
            )
        return explicit

    named = os.environ.get("COMMPASS_CLOUDLAB_USER")
    if named:
        if named not in candidates:
            print(
                f"warning: $COMMPASS_CLOUDLAB_USER {named!r} is not in the manifest's "
                f"login list {candidates!r}; using it anyway",
                file=sys.stderr,
            )
        return named

    local = os.environ.get("USER")
    if local and local in candidates:
        return local

    if len(candidates) == 1:
        return candidates[0]

    picked = sorted(candidates)[0]
    print(
        f"warning: manifest lists multiple SSH users {sorted(candidates)!r}; "
        f"using {picked!r}. Set $COMMPASS_CLOUDLAB_USER or pass --ansible-user "
        "to override.",
        file=sys.stderr,
    )
    return picked


def build_inventory(
    nodes: Iterable[ManifestNode],
    preset: Preset,
    base_dir: str = "/local/commpass",
    cluster_interface: str | None = None,
    ansible_user: str | None = None,
) -> Inventory:
    """Construct an Inventory from manifest nodes + preset metadata.

    `base_dir` defaults to the location used by the parameterized
    `cloudlab/profile.py` and by `ansible/bootstrap.yaml`.

    `cluster_interface`, when None, is detected from the manifest: every
    node's experimental-IP-bearing interface should have the same
    `client_id` (which CloudLab/Emulab udev-renames the Linux device to at
    boot). Override only when the udev rule doesn't apply.

    `ansible_user`, when None, is picked from the union of every node's
    SSH-login list via `_pick_ansible_user` (env var or stderr warning).
    """
    nodes = list(nodes)
    if not nodes:
        raise ValueError("no nodes parsed from manifest")

    # Union of every node's SSH-login list: CloudLab usually lists the
    # same set on every node, but be robust to mismatches.
    all_users: list[str] = []
    for n in nodes:
        for u in n.ssh_users:
            if u not in all_users:
                all_users.append(u)
    if not all_users:
        raise ValueError("manifest has no SSH login info on any node")
    user = _pick_ansible_user(all_users, ansible_user)

    hosts: dict[str, InventoryHost] = {}
    for n in nodes:
        if not n.ssh_host:
            raise ValueError(f"node {n.name!r} has no SSH hostname in the manifest")
        if not n.experiment_ip:
            raise ValueError(f"node {n.name!r} has no experimental-LAN IP in the manifest")
        hosts[n.name] = InventoryHost(
            ansible_host=n.ssh_host,
            cluster_ip=n.experiment_ip,
        )

    if cluster_interface is None:
        iface_names = {n.interface_name for n in nodes if n.interface_name}
        if not iface_names:
            raise ValueError(
                "no interface name detected on any node -- pass --cluster-interface "
                "explicitly, or check that the manifest has <interface client_id=...> "
                "entries on the experimental LAN."
            )
        if len(iface_names) > 1:
            raise ValueError(
                f"manifest has multiple interface names {iface_names!r}; "
                "pass --cluster-interface explicitly to pick one."
            )
        cluster_interface = next(iter(iface_names))

    vars_ = InventoryVars(
        ansible_user=user,
        base_dir=base_dir,
        cluster_interface=cluster_interface,
        build_preset=preset.params.build_preset,
    )
    return Inventory(hosts=hosts, vars_=vars_)


def dump_yaml(inventory: Inventory, preset_name: str = "", description: str = "") -> str:
    """Serialise an Inventory to the YAML shape Ansible expects.

    We hand-roll the YAML rather than depending on a YAML library: the
    output is small and stable, and we want strict control over the
    ordering and comments.
    """
    lines: list[str] = []
    lines.append("---")
    lines.append("# Auto-generated by `commpass-cloudlab inventory`.")
    if preset_name:
        lines.append(f"# Preset:      {preset_name}")
    if description:
        first_line = description.splitlines()[0]
        lines.append(f"# Description: {first_line}")
    lines.append("# Edit by re-running the generator; do not hand-modify.")
    lines.append("")
    lines.append("all:")
    lines.append("  hosts:")
    for name, host in inventory.hosts.items():
        lines.append(f"    {name}:")
        lines.append(f"      ansible_host: {host.ansible_host}")
        lines.append(f'      cluster_ip:   "{host.cluster_ip}"')
    lines.append("")
    lines.append("  vars:")
    lines.append(f"    ansible_user:      {inventory.vars_.ansible_user}")
    lines.append(f'    base_dir:          "{inventory.vars_.base_dir}"')
    lines.append(f'    cluster_interface: "{inventory.vars_.cluster_interface}"')
    lines.append(f"    build_preset:      {inventory.vars_.build_preset}")
    return "\n".join(lines) + "\n"
