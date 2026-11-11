import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import check_includes as ck


def tree(tmp_path: Path, files: dict[str, str]) -> Path:
    for rel, text in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
    return tmp_path


def test_an_include_that_points_up_is_a_violation(tmp_path: Path):
    root = tree(tmp_path, {"include/net/socket.h": '#include "system/system.h"\n', "include/system/system.h": ""})
    report = ck.check(root)
    assert [(v.source, v.target, v.rule) for v in report.violations] == [("include/net/socket.h", "system/system.h", 1)]


def test_down_and_sideways_edges_pass(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "include/system/cluster.h": '#include "net/socket.h"\n#include "system/system.h"\n',
            "include/net/socket.h": "",
            "include/system/system.h": "",
        },
    )
    assert ck.check(root).violations == []


def test_src_mirrors_include(tmp_path: Path):
    root = tree(tmp_path, {"src/net/socket.cpp": '#include "system/system.h"\n', "include/system/system.h": ""})
    assert [v.source for v in ck.check(root).violations] == ["src/net/socket.cpp"]


def test_layers_8_and_9_include_only_the_backend_interface(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "include/runtime/actions/ack.h": '#include "backends/backend.h"\n',
            "include/commpass.h": '#include "backends/registry.h"\n',
            "src/commpass.cpp": '#include "backends/udp/backend.h"\n',
            "include/backends/backend.h": "",
            "include/backends/registry.h": "",
            "include/backends/udp/backend.h": "",
        },
    )
    report = ck.check(root)
    assert [(v.source, v.target, v.rule) for v in report.violations] == [
        ("src/commpass.cpp", "backends/udp/backend.h", 2)
    ]


def test_layer_7_may_include_its_own_transports(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "src/backends/registry.cpp": '#include "backends/rdma/backend.h"\n',
            "include/backends/rdma/backend.h": '#include "backends/backend.h"\n',
            "include/backends/backend.h": "",
        },
    )
    assert ck.check(root).violations == []


def test_a_relative_include_resolves_against_the_including_directory(tmp_path: Path):
    # "socket.h" from backends/afxdp/ is backends/afxdp/socket.h (layer 7, not unmapped);
    # "commpass.h" is the facade wherever it is included from.
    root = tree(
        tmp_path,
        {
            "include/backends/afxdp/backend.h": '#include "socket.h"\n#include "commpass.h"\n',
            "include/backends/afxdp/socket.h": "",
            "include/commpass.h": "",
        },
    )
    report = ck.check(root)
    assert report.unmapped == []
    assert [(v.target, v.rule) for v in report.violations] == [("commpass.h", 1)]


def test_an_allow_listed_edge_is_reported_not_failed(tmp_path: Path, monkeypatch):
    monkeypatch.setattr(ck, "ALLOWED", (("include/net/message.h", "system/system.h", "F-5.5"),))
    root = tree(tmp_path, {"include/net/message.h": '#include "system/system.h"\n', "include/system/system.h": ""})
    report = ck.check(root)
    assert report.violations == []
    assert [(v.source, v.note) for v in report.allowed] == [("include/net/message.h", "F-5.5")]


def test_a_file_the_map_does_not_place_fails(tmp_path: Path):
    root = tree(tmp_path, {"include/actions.h": "", "include/dsm/core.h": ""})
    assert ck.check(root).unmapped == ["include/actions.h", "include/dsm/core.h"]


def test_the_facade_header_includes_only_what_its_signatures_need(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "include/commpass.h": '#include "meta/state.h"\n#include "runtime/registers/register.h"\n#include "xdp/manager.h"\n',
            "include/meta/state.h": "",
            "include/runtime/registers/register.h": "",
            "include/xdp/manager.h": "",
        },
    )
    assert ck.check(root).facade == ["xdp/manager.h"]


def test_the_real_tree_maps_the_root_headers():
    assert ck.layer_of_source("include/commpass.h") == 9
    assert ck.layer_of_source("include/commpass/options.h") == 9
    assert ck.layer_of_source("src/runtime/registers/engine.cpp") == 8
    assert ck.layer_of_include("backends/rdma/backend.h") == 7


REPO = Path(__file__).resolve().parents[2]


def test_the_real_tree_has_no_edge_outside_the_allow_list():
    report = ck.check(REPO)
    assert report.violations == []
    assert report.unmapped == []
    assert report.facade == []
    assert report.allowed == []
    assert ck.ALLOWED == ()  # empty: a new entry is a deliberate decision, not a shortcut


def test_an_angle_include_of_a_project_header_is_an_edge_and_a_system_header_is_not(tmp_path: Path):
    root = tree(
        tmp_path,
        {"include/net/socket.h": "#include <system/system.h>\n#include <net/if.h>\n", "include/system/system.h": ""},
    )
    assert [(v.source, v.target) for v in ck.check(root).violations] == [("include/net/socket.h", "system/system.h")]
