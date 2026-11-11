"""The abbreviation check over the enabled entries: no word of `ABBREVIATIONS` (`idx`, `buf`, `recv`) as an identifier.

The lint cannot see three-letter names (its minimum is three), so this test does, through `check_abbreviations.py`.
The rule has one spelling: the script checks an entry before it is enabled, this test the enabled ones. Comments and
string literals are stripped first. A struct field access is allowed (`->len`, `.len`: the fields of the kernel). So is
a call (`len()`: the accessor of the UDP header, which mirrors `udphdr::len`).
"""

from __future__ import annotations

import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).parent))
from check_abbreviations import (  # noqa: E402
    ABBREVIATIONS,
    REPORTED_ABBREVIATIONS,
    SEGMENTS_ENFORCED,
    files_of,
    hits,
    report,
)
from enabled import ENABLED, TEST_ENTRIES  # noqa: E402


def test_the_enabled_directories_and_the_tests_use_no_abbreviated_name():
    found = hits(files_of(REPO, ENABLED + TEST_ENTRIES), REPO)
    assert found == [], "\n".join(found[:40])


def test_no_enforced_entry_hides_an_abbreviation_in_a_segment():
    """The segment rule over every entry of `SEGMENTS_ENFORCED`, on the real tree.

    A name such as `m_buf` or `hb_ms` fails here, in the gate, and not only when someone runs the script by hand.
    """
    words = ABBREVIATIONS | REPORTED_ABBREVIATIONS
    found = hits(files_of(REPO, SEGMENTS_ENFORCED), REPO, words, segments=True)
    assert found == [], "\n".join(found[:40])


def test_the_examples_are_in_the_rule_5_scope(tmp_path: Path):
    """The examples and the protocol cores are under rule 5 too (`examples/*.cpp`, `examples/protocols/*.h`).

    They are named as entries the way the directories of `include/` and `src/` are.
    """
    (tmp_path / "examples" / "protocols").mkdir(parents=True)
    (tmp_path / "examples" / "demo.cpp").write_text("int main() { int idx = 0; return 0; }\n")
    (tmp_path / "examples" / "protocols" / "core.h").write_text("inline int buf = 0;\n")
    (tmp_path / "examples" / "protocols" / "tests").mkdir()
    (tmp_path / "examples" / "protocols" / "tests" / "core_test.cpp").write_text(
        "int ret = 0;\n"
    )  # a test: not in the scope
    found = hits(files_of(tmp_path, ["examples", "examples/protocols"]), tmp_path)
    assert found == ["examples/demo.cpp:1: idx (idx)", "examples/protocols/core.h:1: buf (buf)"]


def test_the_clean_examples_are_in_the_scope(tmp_path: Path):
    """The paper's programs on the current API (`examples/clean/*.h`, `examples/clean/c_*.cpp`) are an entry.

    They keep their head comments, doc blocks and names like the programs and the protocol headers. Their tests are
    outside the entry.
    """
    (tmp_path / "examples" / "clean" / "tests").mkdir(parents=True)
    (tmp_path / "examples" / "clean" / "c_demo.cpp").write_text("int main() { int idx = 0; return 0; }\n")
    (tmp_path / "examples" / "clean" / "demo_harness.h").write_text("inline int buf = 0;\n")
    (tmp_path / "examples" / "clean" / "tests" / "demo_test.cpp").write_text("int ret = 0;\n")
    found = hits(files_of(tmp_path, ["examples/clean"]), tmp_path)
    assert found == ["examples/clean/c_demo.cpp:1: idx (idx)", "examples/clean/demo_harness.h:1: buf (buf)"]


def test_the_report_has_one_line_per_entry_of_the_tests():
    """The report counts the three test entries like any other: one line each, the enforced and the reported words."""
    lines = report(TEST_ENTRIES, REPO)
    assert [hit.split(":")[0] for hit in lines] == TEST_ENTRIES
    assert all("enforced " in hit and "reported " in hit for hit in lines)


def test_the_c_sources_are_under_rule_5(tmp_path: Path):
    """The embedded BPF programs (`src/xdp/*.c`) are read by rule 5 like the C++: their locals are named the same way."""
    (tmp_path / "src" / "xdp").mkdir(parents=True)
    (tmp_path / "include" / "xdp").mkdir(parents=True)
    (tmp_path / "src" / "xdp" / "program.c").write_text("int ret = 0;\n")
    (tmp_path / "src" / "xdp" / "store.cpp").write_text("int idx = 0;\n")
    found = hits(files_of(tmp_path, ["xdp"]), tmp_path)
    assert found == ["src/xdp/program.c:1: ret (ret)", "src/xdp/store.cpp:1: idx (idx)"]


def test_the_bpf_programs_context_parameter_is_the_kernels_name(tmp_path: Path):
    """`struct xdp_md *ctx` is how the kernel's own programs name a BPF program's context; the embedded C keeps it, the
    C++ does not."""
    (tmp_path / "src" / "xdp").mkdir(parents=True)
    (tmp_path / "include" / "xdp").mkdir(parents=True)
    (tmp_path / "src" / "xdp" / "program.c").write_text("int program(struct xdp_md *ctx) { return ctx->data; }\n")
    (tmp_path / "src" / "xdp" / "store.cpp").write_text("int ctx = 0;\n")
    found = hits(files_of(tmp_path, ["xdp"]), tmp_path, ABBREVIATIONS | REPORTED_ABBREVIATIONS, segments=True)
    assert found == ["src/xdp/store.cpp:1: ctx (ctx)"]


def test_receive_and_multicast_are_written_in_full(tmp_path: Path):
    """`recv` and `mcast` are the tree's words no more: `receive` and `multicast`, as the public API says them.

    The kernel's and libibverbs' names keep theirs: a field (`attr.recv_cq`), a call (`recv(...)`, `ibv_post_recv(...)`)
    and a type of the allowed list (`ibv_recv_wr`).
    """
    (tmp_path / "src" / "backends").mkdir(parents=True)
    (tmp_path / "include" / "backends").mkdir(parents=True)
    (tmp_path / "src" / "backends" / "own.cpp").write_text(
        "std::size_t recv_slots = 0;\nbool m_mcast = false;\nint mcast = 0;\nstruct RecvQueue {};\n"
    )
    (tmp_path / "src" / "backends" / "theirs.cpp").write_text(
        "ibv_recv_wr request{};\nattr.recv_cq = queue.get();\nattr.cap.max_recv_wr = 8;\n"
        "ssize_t got = ::recv(fd, data, size, 0);\nint rc = ibv_post_recv(qp, &request, &bad);\n"
        'throw std::runtime_error("recv failed");  // recv, in a comment\n'
    )
    found = hits(files_of(tmp_path, ["backends"]), tmp_path, ABBREVIATIONS, segments=True)
    assert found == [
        "src/backends/own.cpp:1: recv (recv_slots)",
        "src/backends/own.cpp:2: mcast (m_mcast)",
        "src/backends/own.cpp:3: mcast (mcast)",
    ]
