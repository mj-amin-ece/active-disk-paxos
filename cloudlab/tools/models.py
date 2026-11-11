"""Pydantic v2 schemas for commpass CloudLab presets and inventories.

Two concerns live here:

1. Validating the JSON preset files under cloudlab/presets/: what shape
   a "cluster shape we use for an experiment" must have.
2. Constructing the inventory YAML emitted by `commpass-cloudlab inventory`:
   the shape Ansible expects.

Pydantic v2 gives us run-time validation, IDE autocompletion via the type
checker, and an auto-generated JSON Schema (see `commpass-cloudlab schema`).
"""

from __future__ import annotations

from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field, field_validator

# ---------------------------------------------------------------------------
# Preset (cloudlab/presets/<name>.json)
# ---------------------------------------------------------------------------

BuildPreset = Literal["debug", "release", "asan", "tsan", "ubsan"]
"""CMake presets defined by commpass's CMakePresets.json."""


class PresetParams(BaseModel):
    """The parameter block of a preset: what the CloudLab portal form expects."""

    model_config = ConfigDict(extra="forbid")

    node_count: Annotated[int, Field(ge=2, le=32, description="Cluster size; same as the profile's node_count.")]

    hardware: Annotated[
        str,
        Field(
            min_length=1,
            description="CloudLab hardware class, e.g. 'r320' (IB-native), 'xl170' "
            "(ConnectX-4 Lx 25 GbE), 'r6525' (ConnectX-5 100 GbE), "
            "'r7525' (BlueField-2). See cloudlab/profile.py for the full list.",
        ),
    ]

    os_image: Annotated[
        str, Field(min_length=1, description="Disk-image URN; e.g. swarm-kv-24.04 on APT, or stock Ubuntu.")
    ]

    link_speed_kbps: Annotated[int, Field(ge=0, description="Experimental LAN bandwidth in kbps; 0 = cluster default.")]

    experiment_subnet_octet: Annotated[
        int, Field(ge=1, le=254, description="Third octet of the experimental /24 (10.10.X.0/24).")
    ]

    auto_bootstrap: Annotated[bool, Field(description="True: profile startup script runs prepare + bootstrap.")] = False

    commpass_repo: Annotated[str, Field(description="Git URL (only used when auto_bootstrap is true).")] = (
        "https://github.com/swystems/commpass.git"
    )

    commpass_branch: Annotated[
        str, Field(min_length=1, description="Git branch / tag (only used when auto_bootstrap is true).")
    ] = "dev"

    build_preset: Annotated[BuildPreset, Field(description="CMake preset to configure + build with.")] = "release"

    @field_validator("os_image")
    @classmethod
    def _check_urn_or_filler(cls, v: str) -> str:
        if v == "FILL_ME_IN":
            return v
        if not v.startswith("urn:publicid:IDN+"):
            raise ValueError(
                "os_image must be a CloudLab URN like "
                "'urn:publicid:IDN+...+image+...//...' (or 'FILL_ME_IN' "
                "for placeholder presets)."
            )
        return v


class Preset(BaseModel):
    """A named cluster shape recorded under cloudlab/presets/<name>.json."""

    model_config = ConfigDict(extra="forbid", populate_by_name=True)

    # Optional editor-autocomplete pointer to preset.schema.json. Declared so
    # that `extra="forbid"` still rejects genuine typos while permitting the
    # conventional `$schema` key. Ignored by the tooling.
    schema_uri: Annotated[
        str | None, Field(alias="$schema", description="Path to preset.schema.json, for editor autocomplete.")
    ] = None

    name: Annotated[
        str,
        Field(
            min_length=1, pattern=r"^[a-z][a-z0-9-]*$", description="Lowercase-dash-name, used in inventory filenames."
        ),
    ]
    description: Annotated[str, Field(min_length=1)]
    cluster_hint: Annotated[str, Field(min_length=1, description="CloudLab cluster hint, e.g. 'apt.emulab.net'.")]
    use_for: Annotated[str, Field(min_length=1, description="Thesis-chapter or experiment this preset is for.")]
    served: Annotated[
        str | None,
        Field(
            description="A campaign preset (presets/campaigns/): the study of the paper or the thesis it served. "
            "Absent on a developer's preset."
        ),
    ] = None
    params: PresetParams


# ---------------------------------------------------------------------------
# Parsed manifest node (output of tools.manifest)
# ---------------------------------------------------------------------------


class ManifestNode(BaseModel):
    """One node as parsed from a CloudLab experiment manifest XML."""

    model_config = ConfigDict(extra="forbid")

    name: str
    ssh_host: str | None = None
    # Every SSH login the manifest exposes for this node. CloudLab lists
    # the project owner plus every member who has access. The *one* you
    # want to use is picked downstream in tools.inventory.build_inventory.
    ssh_users: list[str] = []
    experiment_ip: str | None = None
    # Logical interface name (geni:interface client_id) of the interface
    # carrying the experimental IP. On CloudLab/Emulab nodes the Linux
    # device is renamed via udev to match this client_id at boot.
    interface_name: str | None = None
    hardware: str | None = None


# ---------------------------------------------------------------------------
# Ansible inventory (output of tools.inventory)
# ---------------------------------------------------------------------------


class InventoryHost(BaseModel):
    model_config = ConfigDict(extra="forbid")
    ansible_host: str
    cluster_ip: str


class InventoryVars(BaseModel):
    model_config = ConfigDict(extra="forbid")
    ansible_user: str
    base_dir: str = "/local/commpass"
    cluster_interface: str = "if-experimental"
    build_preset: BuildPreset = "release"


class Inventory(BaseModel):
    """Top-level inventory document. Emitted as YAML with the standard
    ansible flat-inventory shape: top-level `all:` with `hosts:` and `vars:`."""

    model_config = ConfigDict(extra="forbid")

    hosts: dict[str, InventoryHost]
    vars_: InventoryVars
