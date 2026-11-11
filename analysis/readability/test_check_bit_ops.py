"""The bit-operation check: every integer shift, mask, xor, not and multiplication by an unlisted literal is explained.

The explanation is a comment on its line or the line above, or the doc block of the function it sits in.
"""

import subprocess
import sys
from pathlib import Path

import pytest

try:
    import clang.cindex  # noqa: F401  (the system interpreter's binding, matching its libclang)
except ImportError:  # the uv environment has no binding: this file runs under `python3 -m pytest`, as the gate does
    pytest.skip("clang.cindex is not available in this interpreter", allow_module_level=True)

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = HERE / "fixtures" / "bit_ops"


def run(*args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(HERE / "check_bit_ops.py"), *args], capture_output=True, text=True, check=False
    )


def findings(name: str) -> list[str]:
    return [hit for hit in run(str(FIXTURES / name)).stdout.splitlines() if ": bit-op: " in hit]


def clean(name: str) -> None:
    r = run(str(FIXTURES / name))
    assert r.returncode == 0 and r.stderr == "" and ": bit-op: " not in r.stdout, (r.stdout, r.stderr)


def test_a_shift_with_a_comment_on_its_line_or_above_or_in_a_documented_helper_passes():
    clean("explained.h")


def test_an_unexplained_shift_or_xor_mask_not_and_multiplication_are_found():
    found = findings("unexplained.h")
    operators = sorted(hit.split("bit-op: ")[1].split()[0] for hit in found)
    assert operators == sorted(["<<", "|", "^", "&", "*", "~", "|=", "<<"]), found


def test_an_operation_inside_a_macros_argument_is_found_whether_the_macro_is_defined_or_not():
    """An expectation of a test is the argument of a macro. Where the macro expands, the extents of the operator and
    of its operands collapse onto the macro's name, and only the tokens keep their places. Where the macro's header is
    not found, the argument parses as a plain expression. A machine with gtest installed parses a test the first way,
    one without it the second: the check must find the same operations both ways. An operation that a macro of
    another header brings (the mask under `WIFEXITED`) is written elsewhere and is not a finding here."""
    found = findings("macro_argument.h")
    assert [hit.split(":")[-3] + ":" + hit.split("bit-op: ")[1].split()[0] for hit in found] == [
        "8:&",
        "9:*",
        "13:|",
    ], found


def test_stream_insertion_template_closer_destructor_and_logical_operators_are_not_findings():
    clean("look_alikes.h")


def test_report_mode_counts_and_exits_zero_while_enforcement_follows_the_list(monkeypatch):
    r = run("--report", str(FIXTURES))
    assert r.returncode == 0 and "analysis:" in r.stdout and "bit-op" not in r.stdout, r.stdout
    monkeypatch.setenv("HYGIENE_BIT_OPS_ENFORCED", "analysis")
    assert run(str(FIXTURES / "unexplained.h")).returncode == 1
    monkeypatch.setenv("HYGIENE_BIT_OPS_ENFORCED", "")
    assert run(str(FIXTURES / "unexplained.h")).returncode == 0


def test_report_mode_fails_on_an_enforced_finding_and_a_prefix_enforces(monkeypatch):
    """The gate runs the check once, in report mode: it prints the counts and exits by the enforced list.

    The list names directory prefixes (a layer: `include/utils`), not top-level directories alone.
    """
    monkeypatch.setenv("HYGIENE_BIT_OPS_ENFORCED", "analysis/readability/fixtures")
    r = run("--report", str(FIXTURES / "unexplained.h"))
    assert r.returncode == 1 and "analysis: 8 unexplained" in r.stdout, r.stdout
    monkeypatch.setenv("HYGIENE_BIT_OPS_ENFORCED", "analysis/milestone")
    assert run("--report", str(FIXTURES / "unexplained.h")).returncode == 0


def test_the_pool_is_bounded_for_the_hosts_memory():
    """A parse of one test unit holds 240 to 350 MB. Sixteen workers beside the four test VMs fill a 23 GB host, and
    the run is killed. The pool takes at most MAX_WORKERS processes."""
    import os

    import check_bit_ops

    assert check_bit_ops.MAX_WORKERS == 4
    assert check_bit_ops.worker_count() == min(os.cpu_count() or 1, 4)
