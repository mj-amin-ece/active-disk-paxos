"""The repository layout: where the tests, the protocol cores and the frozen copies of the paper's programs live."""

from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# The areas a test lives under: the layers of include/ and `facade` for the tests of Commpass itself.
AREAS = {"utils", "mem", "net", "system", "discovery", "meta", "xdp", "backends", "runtime", "facade"}


def test_three_test_binaries_are_declared():
    # the targets are named through ${PROJECT_NAME}, as every target of the tree
    tests = (ROOT / "tests" / "CMakeLists.txt").read_text()
    assert "${PROJECT_NAME}_test" in tests and "${PROJECT_NAME}_privileged_test" in tests
    assert "LABELS unit" in tests and "LABELS privileged" in tests
    protocols = (ROOT / "examples" / "protocols" / "CMakeLists.txt").read_text()
    assert "${PROJECT_NAME}_protocols_test" in protocols and "LABELS protocols" in protocols


def test_no_test_file_left_at_the_top_of_tests():
    # every test lives in unit/, privileged/ or examples/protocols/tests/
    assert not list((ROOT / "tests").glob("*.cpp")), "move it to tests/unit or tests/privileged"


def test_protocol_cores_live_under_examples_protocols():
    for core in ("abd_core.h", "abd_classic_core.h", "vr_core.h", "latency_dump.h"):
        assert (ROOT / "examples" / "protocols" / core).is_file()
        assert not (ROOT / "examples" / core).exists()


def test_examples_glob_is_not_recursive():
    text = (ROOT / "examples" / "CMakeLists.txt").read_text()
    assert "GLOB_RECURSE" not in text, "a recursive glob would turn the protocol tests into example binaries"


def test_frozen_copies_live_next_to_the_count_and_out_of_the_build():
    # The paper's programs on the current API live under examples/clean (built, tested, not counted); the frozen
    # text the paper counts stays apart under analysis/loc/programs.
    assert (ROOT / "examples" / "clean" / "README.md").is_file() and (
        ROOT / "examples" / "clean" / "CMakeLists.txt"
    ).is_file()
    assert not any((ROOT / "examples" / "clean").glob("*.md.orig"))
    programs = ROOT / "analysis" / "loc" / "programs"
    for rel in (
        "fd_harness.h",
        "vr_harness.h",
        "vr/c_vr.cpp",
        "abd/c_abd.cpp",
        "abd/c_abd.h",
        "fide_multicast/c_fide_multicast.cpp",
        "fide_onesided_write/c_fide_onesided_write.cpp",
        "ufd_onesided_read/c_ufd_onesided_read.cpp",
        "ufd_two_sided/c_ufd_two_sided.cpp",
    ):
        assert (programs / rel).is_file(), rel
    assert (programs / "README.md").is_file()
    count = (ROOT / "analysis" / "loc" / "count_loc.py").read_text()
    assert "examples/clean" not in count and 'REPO / "analysis/loc/programs"' in count


def test_every_test_lives_in_an_area_and_ends_in_test():
    """The directory decides the binary and the privilege, and the area under it names the layer of the file under
    test (tests/unit/<area>/, tests/privileged/<area>/). Every file is `<name>_test.cpp`."""
    for binary in ("unit", "privileged"):
        root = ROOT / "tests" / binary
        assert not list(root.glob("*.cpp")), f"a test at the top of tests/{binary}: move it under its area"
        for path in root.rglob("*.cpp"):
            area = path.relative_to(root).parts[0]
            assert area in AREAS, (str(path), "is not under an area")
            assert path.name.endswith("_test.cpp"), str(path)
