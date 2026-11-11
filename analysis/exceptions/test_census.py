import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import census


def test_census_lists_every_throw_with_type_and_message(tmp_path: Path):
    src = tmp_path / "a.cpp"
    src.write_text(
        "void f() {\n"
        '  throw std::runtime_error("Buffer already released");\n'
        "  throw ConfigError(ErrorCode::AFXDP_UNSTEERED_QUEUES, verdict.reason);\n"
        '  if (x) throw std::invalid_argument("Invalid policy");\n'
        "}\n"
    )
    rows = census.throws([tmp_path])
    assert [(r.file.name, r.line, r.type, r.message) for r in rows] == [
        ("a.cpp", 2, "std::runtime_error", "Buffer already released"),
        ("a.cpp", 3, "ConfigError", None),
        ("a.cpp", 4, "std::invalid_argument", "Invalid policy"),
    ]


def test_census_markdown_has_one_row_per_throw(tmp_path: Path):
    (tmp_path / "b.h").write_text(
        'throw EnvironmentError(ErrorCode::CGROUP_WRITE, fmt::format("cpuset.cpus = {}", x));\n'
    )
    text = census.markdown(census.throws([tmp_path]), root=tmp_path)
    assert "| `b.h:1` | `EnvironmentError` | `cgroup-write` | cpuset.cpus = {} |" in text


# Every throw is one of the three classes with a code. The census checks it,
# takes the names from error.h, skips comments, lists rethrows.
def test_check_refuses_an_untyped_throw(tmp_path: Path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text('void f() { throw std::runtime_error("x"); }\n')
    (src / "b.cpp").write_text('void g() { throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "y"); }\n')
    rows = census.throws([src])
    untyped = census.untyped(rows)
    assert [r.line for r in untyped] == [1] and untyped[0].file.name == "a.cpp"


def test_names_come_from_to_string(tmp_path: Path):
    header = tmp_path / "error.h"
    header.write_text('case ErrorCode::CAPACITY: return "capacity";\ncase ErrorCode::SOCKET_IO: return "socket-io";\n')
    assert census.code_names(header) == {"CAPACITY": "capacity", "SOCKET_IO": "socket-io"}


def test_generate_has_one_section_per_code_with_when_and_do(tmp_path: Path):
    header = tmp_path / "error.h"
    header.write_text(
        "enum class ErrorCode {\n"
        "  // configuration: x (ConfigError)\n"
        "  CAPACITY,///< a pool is exhausted. Do: fewer in flight.\n"
        "  // environment: y (EnvironmentError)\n"
        "  SOCKET_IO,///< a syscall failed. Do: restart.\n"
        "};\n"
        'case ErrorCode::CAPACITY: return "capacity";\n'
        'case ErrorCode::SOCKET_IO: return "socket-io";\n'
    )
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text('throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "pool exhausted");\n')
    page = census.generate(header, [src], conditions="counters here", root=tmp_path)
    assert "### `capacity`" in page and "a pool is exhausted" in page and "fewer in flight" in page
    assert "- `src/a.cpp`: `pool exhausted`\n" in page  # the file and the message; a line number would rot
    assert "### `socket-io`" in page and "No site throws it." in page.split("### `socket-io`")[1].split("###")[0]
    assert "counters here" in page


def test_a_doc_comment_is_not_a_throw_and_a_rethrow_is_listed_as_one(tmp_path: Path):
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text(
        '   * \\throw std::out_of_range("x") when the index is past the end\n'
        '  // throw std::runtime_error("y") was here\n'
        "  } catch (...) {\n    throw;\n  }\n"
    )
    rows = census.throws([src])
    assert [(r.line, r.type) for r in rows] == [(4, "(rethrow)")]
    assert census.untyped(rows) == []


REPO = Path(__file__).resolve().parents[2]


def test_no_public_header_documents_a_standard_exception_as_thrown():
    # Every throw of the library carries a code. The doc comment a user reads in the IDE names the class and the
    # code, never a standard type a `catch (const std::out_of_range &)` would miss.
    stale = []
    for path in sorted((REPO / "include").rglob("*.h")):
        for number, line in enumerate(path.read_text().splitlines(), 1):
            if (
                re.search(r"\\throws?\s+std::", line) and "std::bad_alloc" not in line
            ):  # new's own failure is the standard library's
                stale.append(f"{path.relative_to(REPO)}:{number}")
    assert stale == [], stale


def test_a_code_comment_over_several_lines_is_read_whole(tmp_path: Path):
    """The formatter wraps a long `///<` comment onto continuation lines. The when and the do are read across them."""
    header = tmp_path / "error.h"
    header.write_text(
        "enum class ErrorCode {\n"
        "  // configuration: x (ConfigError)\n"
        "  CAPACITY,  ///< a pool is exhausted because more frames are in flight than\n"
        "             ///< the arena holds. Do: keep fewer in flight, or size the arena\n"
        "  ///< for the burst.\n"
        "  OTHER,  ///< another cause. Do: something else.\n"
        "};\n"
        'case ErrorCode::CAPACITY: return "capacity";\n'
        'case ErrorCode::OTHER: return "other";\n'
    )
    capacity, other = census.parse_codes(header)
    assert capacity.when == "a pool is exhausted because more frames are in flight than the arena holds"
    assert capacity.do == "keep fewer in flight, or size the arena for the burst"
    assert (other.when, other.do) == ("another cause", "something else")


def test_every_code_of_the_library_has_a_when_and_a_do():
    """A code whose comment the parser cannot split would print an empty **Do** on the page."""
    incomplete = [c.name for c in census.parse_codes() if not c.when or not c.do]
    assert incomplete == []


def test_the_sites_of_a_code_are_listed_once_per_file_and_message(tmp_path: Path):
    """Two throws of one code with one message in one file are one row that says how many sites it stands for."""
    header = tmp_path / "error.h"
    header.write_text(
        "enum class ErrorCode {\n"
        "  // configuration: x (ConfigError)\n"
        "  CAPACITY,  ///< a pool is exhausted. Do: fewer in flight.\n"
        "};\n"
        'case ErrorCode::CAPACITY: return "capacity";\n'
    )
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text(
        'throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "pool exhausted");\n'
        'throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "pool exhausted");\n'
        'throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "a `slot` is missing");\n'
    )
    page = census.generate(header, [src], conditions="", root=tmp_path)
    assert page.count("- `src/a.cpp`: `pool exhausted` (2 sites)\n") == 1
    assert "- `src/a.cpp`: ``a `slot` is missing``\n" in page
    assert "a.cpp:" not in page


def test_a_message_built_at_the_site_is_still_located(tmp_path: Path):
    """A message that is not one literal names what builds it: the literal it starts with, or the helper that returns
    it. A row that said only "built at the site" would locate nothing on a page without line numbers."""
    header = tmp_path / "error.h"
    header.write_text(
        "enum class ErrorCode {\n"
        "  // environment: y (EnvironmentError)\n"
        "  VERBS_SETUP,  ///< a verbs object failed. Do: read the errno.\n"
        "  PLANE_UNSUPPORTED,  ///< no plane. Do: ask first.\n"
        "};\n"
        'case ErrorCode::VERBS_SETUP: return "verbs-setup";\n'
        'case ErrorCode::PLANE_UNSUPPORTED: return "plane-unsupported";\n'
    )
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text(
        'throw EnvironmentError(ErrorCode::VERBS_SETUP, std::string("Failed to modify: rc=") + std::to_string(rc));\n'
        "throw EnvironmentError(ErrorCode::VERBS_SETUP, busy_interface_message(ifindex, holder));\n"
        "throw EnvironmentError(missing ? ErrorCode::PLANE_UNSUPPORTED : ErrorCode::VERBS_SETUP,\n"
        '                       "one-sided plane unsupported: " + gate->reason);\n'
    )
    page = census.generate(header, [src], conditions="", root=tmp_path)
    assert "- `src/a.cpp`: `Failed to modify: rc=`, then values built at the site\n" in page
    assert "- `src/a.cpp`: built by `busy_interface_message`\n" in page
    assert "- `src/a.cpp`: `one-sided plane unsupported: `, then values built at the site\n" in page
    assert "the message is built at the site" not in page
