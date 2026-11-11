"""The entries the comment check, the lint's readability checks and the abbreviation check cover.

The files of an entry keep a head comment and their doc blocks (`check_comments.py`). Its headers are linted through
the units that include them (`tidy.py`). Its identifiers hold no abbreviation (`test_abbreviations.py`).

An entry is a directory of `include/` and `src/` (`utils`, `backends`, ...), or one of the five that are not:

- the facade (`include/commpass.h`, `include/commpass/`, `src/commpass.cpp`);
- the programs (`examples/*.cpp`);
- the protocol cores and shared headers (`examples/protocols/*.h`);
- the paper's programs on the current API (`examples/clean/*.h`, `examples/clean/c_*.cpp`);
- the example backends (`examples/backends/`).

`ENABLED` names the whole of `include/`, `src/` and those five. The tests under `tests/`, `examples/protocols/tests/`
and `examples/clean/tests/` are entries of their own (`TEST_ENTRIES`), outside `ENABLED`. A new directory of
`include/` or `src/` is added to `ENABLED`.
"""

from __future__ import annotations

from pathlib import Path

FACADE = "commpass"
PROGRAMS = "examples"
PROTOCOLS = "examples/protocols"
CLEAN = "examples/clean"
IO_URING = "examples/backends"
TESTS = "tests"
PROTOCOL_TESTS = "examples/protocols/tests"
CLEAN_TESTS = "examples/clean/tests"

ENABLED: list[str] = [
    "utils",
    "mem",
    "net",
    "system",
    "discovery",
    "meta",
    "xdp",
    "backends",
    "runtime",
    FACADE,
    PROGRAMS,
    PROTOCOLS,
    CLEAN,
    IO_URING,
]
# The entries of the tests: the abbreviation report and the lint over the headers read them, and the comment check
# reads one only when it is named. `tests` covers everything under `tests/`, `tests/support` included.
TEST_ENTRIES: list[str] = [TESTS, PROTOCOL_TESTS, CLEAN_TESTS]


def headers_of(root: Path, entry: str) -> list[Path]:
    """The headers an entry covers, under `root`."""
    if entry == FACADE:
        return [root / "include" / "commpass.h", *sorted((root / "include" / "commpass").rglob("*.h"))]
    if entry == PROGRAMS:
        return []
    if entry == PROTOCOLS:
        return sorted((root / "examples" / "protocols").glob("*.h"))
    if entry == CLEAN:
        return sorted((root / "examples" / "clean").glob("*.h"))
    if entry == IO_URING:
        return sorted((root / "examples" / "backends").rglob("*.h"))
    if entry == TESTS:
        return sorted((root / "tests").rglob("*.h"))
    if entry in (PROTOCOL_TESTS, CLEAN_TESTS):
        return sorted((root / entry).glob("*.h"))
    return sorted((root / "include" / entry).rglob("*.h"))


def sources_of(root: Path, entry: str) -> list[Path]:
    """The sources an entry covers, under `root`."""
    if entry == FACADE:
        return [root / "src" / "commpass.cpp"]
    if entry == PROGRAMS:
        return sorted((root / "examples").glob("*.cpp"))
    if entry == PROTOCOLS:
        return []
    if entry == CLEAN:
        return sorted((root / "examples" / "clean").glob("c_*.cpp"))
    if entry == IO_URING:
        return sorted((root / "examples" / "backends").rglob("*.cpp"))
    if entry == TESTS:
        return sorted((root / "tests").rglob("*.cpp"))
    if entry in (PROTOCOL_TESTS, CLEAN_TESTS):
        return sorted((root / entry).glob("*.cpp"))
    # The embedded BPF programs are C sources of the xdp layer: their comments are read too.
    return sorted((root / "src" / entry).rglob("*.cpp")) + sorted((root / "src" / entry).rglob("*.c"))


def files_of(root: Path, entries: list[str]) -> list[Path]:
    """The headers and sources of the entries, under `root`, in path order."""
    return sorted(path for entry in entries for path in headers_of(root, entry) + sources_of(root, entry))


def entry_of(path: Path) -> str | None:
    """The entry a repository-relative file belongs to, or None for a file outside the scope (a test, the tooling)."""
    parts = path.parts
    if parts and parts[0] == "tests":
        return TESTS
    if len(parts) >= 4 and parts[0] == "examples" and parts[2] == "tests" and parts[1] in ("protocols", "clean"):
        return PROTOCOL_TESTS if parts[1] == "protocols" else CLEAN_TESTS
    if len(parts) >= 2 and parts[0] in ("include", "src"):
        if parts[1] in ("commpass.h", "commpass.cpp", "commpass"):
            return FACADE
        return parts[1] if len(parts) >= 3 else None
    if len(parts) == 2 and parts[0] == "examples" and parts[1].endswith(".cpp"):
        return PROGRAMS
    if len(parts) == 3 and parts[0] == "examples" and parts[1] == "protocols" and parts[2].endswith(".h"):
        return PROTOCOLS
    if (
        len(parts) == 3
        and parts[0] == "examples"
        and parts[1] == "clean"
        and (parts[2].endswith(".h") or (parts[2].startswith("c_") and parts[2].endswith(".cpp")))
    ):
        return CLEAN
    if len(parts) >= 3 and parts[0] == "examples" and parts[1] == "backends":
        return IO_URING
    return None
