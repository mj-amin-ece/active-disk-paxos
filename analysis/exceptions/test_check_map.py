import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import census
import check_map as cm

HEADER = (
    "enum class ErrorCode {\n  // configuration: x (ConfigError)\n"
    "  CAPACITY,///< a pool is exhausted. Do: fewer in flight.\n};\n"
    'case ErrorCode::CAPACITY: return "capacity";\n'
)


def _tree(tmp_path: Path) -> tuple[Path, Path]:
    header = tmp_path / "error.h"
    header.write_text(HEADER)
    src = tmp_path / "src"
    src.mkdir()
    (src / "a.cpp").write_text('throw commpass::ConfigError(commpass::ErrorCode::CAPACITY, "pool exhausted");\n')
    return header, src


def test_a_page_that_matches_the_generated_one_passes(tmp_path: Path):
    header, src = _tree(tmp_path)
    page = census.generate(header, [src], conditions="counters", root=tmp_path)
    assert cm.check(header, [src], "counters", page, tmp_path) == []


def test_a_stale_page_is_reported_as_a_diff(tmp_path: Path):
    header, src = _tree(tmp_path)
    page = census.generate(header, [src], conditions="counters", root=tmp_path).replace(
        "pool exhausted", "pool drained"
    )
    diff = cm.check(header, [src], "counters", page, tmp_path)
    assert any(line.startswith("-") and "pool drained" in line for line in diff)
    assert any(line.startswith("+") and "pool exhausted" in line for line in diff)


def test_main_exits_one_on_an_untyped_throw_before_diffing(tmp_path: Path, capsys):
    (tmp_path / "include" / "utils").mkdir(parents=True)
    (tmp_path / "include" / "utils" / "error.h").write_text(HEADER)
    (tmp_path / "src").mkdir()
    (tmp_path / "src" / "a.cpp").write_text('throw std::runtime_error("No such thing");\n')
    (tmp_path / "analysis" / "exceptions").mkdir(parents=True)
    (tmp_path / "analysis" / "exceptions" / "conditions.md").write_text("counters\n")
    (tmp_path / "map.md").write_text("nothing\n")
    assert cm.main(["--root", str(tmp_path), "--map", str(tmp_path / "map.md")]) == 1
    assert "src/a.cpp:1" in capsys.readouterr().out


REPO = Path(__file__).resolve().parents[2]


def test_the_committed_map_is_the_generated_one():
    page = (REPO / "docs/internal/internals/exceptions.md").read_text()
    conditions = (REPO / "analysis/exceptions/conditions.md").read_text()
    assert cm.check(REPO / "include/utils/error.h", [REPO / "include", REPO / "src"], conditions, page, REPO) == []


def test_doc_comments_name_existing_codes():
    """A doc comment that documents a throw names a code `to_string` gives, never one that does not exist."""
    import re

    repo = Path(__file__).resolve().parents[2]
    names = set(census.code_names().values()) | set(census.code_names().keys())
    bad = []
    for p in sorted(list((repo / "include").rglob("*.h")) + list((repo / "src").rglob("*.cpp"))):
        for m in re.finditer(r"\\throws `?\w+Error`? ?\(([^)]*)\)", p.read_text()):
            inside = m.group(1)
            codes = re.findall(r"`([a-z]+(?:-[a-z]+)*)`", inside) or (
                [inside] if re.fullmatch(r"[a-z]+(?:-[a-z]+)*", inside) else []
            )
            for code in codes:
                if code not in names:
                    bad.append(f"{p.relative_to(repo)}: {code}")
    assert bad == [], "\n".join(bad[:20])
