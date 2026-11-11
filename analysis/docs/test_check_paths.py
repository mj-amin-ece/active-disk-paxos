import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import check_paths as cp


def tree(tmp_path: Path, files: dict[str, str]) -> Path:
    for rel, text in files.items():
        p = tmp_path / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
    return tmp_path


def test_a_backtick_path_that_does_not_exist_is_missing(tmp_path: Path):
    root = tree(tmp_path, {"docs/internal/a.md": "see `include/gone.h` and `include/here.h`\n", "include/here.h": ""})
    assert [(m.page, m.line, m.path) for m in cp.check(root)] == [("docs/internal/a.md", 1, "include/gone.h")]


def test_a_github_link_is_a_path_too(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "docs/internal/a.md": "[x](https://github.com/swystems/commpass/blob/main/src/gone.cpp) [y](https://github.com/swystems/commpass/tree/main/src/net)\n",
            "src/net/socket.cpp": "",
        },
    )
    assert [m.path for m in cp.check(root)] == ["src/gone.cpp"]


def test_line_suffixes_slashes_and_page_relative_paths_resolve(tmp_path: Path):
    # Review Focus 4: `src/x.cpp:42`, `tests/unit/`, and cloudlab/README.md's `tools/matrix.py`
    root = tree(
        tmp_path,
        {
            "docs/internal/a.md": "`src/x.cpp:42` `src/x.cpp:42-50` `tests/unit/`\n",
            "src/x.cpp": "",
            "tests/unit/t.cpp": "",
            "cloudlab/README.md": "`tools/matrix.py`\n",
            "cloudlab/tools/matrix.py": "",
        },
    )
    assert cp.check(root) == []


def test_a_program_is_named_by_its_source(tmp_path: Path):
    root = tree(tmp_path, {"docs/internal/a.md": "run `examples/abd` and `examples/gone`\n", "examples/abd.cpp": ""})
    assert [m.path for m in cp.check(root)] == ["examples/gone"]


def test_globs_braces_and_non_tree_tokens_are_skipped(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "docs/internal/a.md": "`include/xdp/gen/*` `include/meta/{condition,update}.h` `net::Socket` `a/b` `build_*.sh`\n"
        },
    )
    assert cp.check(root) == []


def test_a_qualified_name_is_not_a_path(tmp_path: Path):
    root = tree(tmp_path, {"AGENTS.md": "When `src/commpass.cpp::run` changes\n", "src/commpass.cpp": ""})
    assert cp.check(root) == []


def test_a_hidden_component_is_generated_content_not_a_path(tmp_path: Path):
    # vm/.vagrant/... exists on a developer's machine and not on a fresh checkout; .github itself is a tree entry
    root = tree(
        tmp_path,
        {
            "docs/internal/a.md": "`vm/.vagrant/provisioners/ansible/inventory/x` `.github/workflows/check.yml`\n",
            ".github/workflows/check.yml": "",
        },
    )
    assert cp.check(root) == []


def test_a_page_outside_the_listed_ones_is_not_read(tmp_path: Path):
    root = tree(tmp_path, {"docs/notes/plan.md": "`include/old.h`\n", "AGENTS.md": "`include/old.h`\n"})
    assert [m.page for m in cp.check(root)] == ["AGENTS.md"]


def test_the_readmes_of_the_tools_are_pages(tmp_path: Path):
    root = tree(
        tmp_path,
        {
            "analysis/layering/README.md": "`src/gone.cpp`\n",
            "ansible/README.md": "`ansible/commpass/gone.yaml`\n",
            "README.md": "`vm/Vagrantfile`\n",
            "vm/Vagrantfile": "",
        },
    )
    assert sorted(m.page for m in cp.check(root)) == ["analysis/layering/README.md", "ansible/README.md"]


def test_main_exits_one_and_names_the_page_line_and_path(tmp_path: Path, capsys):
    root = tree(tmp_path, {"README.md": "x\n`src/gone.cpp`\n"})
    assert cp.main(["--root", str(root)]) == 1
    assert "README.md:2: src/gone.cpp does not exist" in capsys.readouterr().out


REPO = Path(__file__).resolve().parents[2]


def test_a_gitignored_path_is_deliberately_absent_not_missing(tmp_path: Path):
    """A path `.gitignore` excludes is absent on purpose; a path nobody ignores is still missing.

    `cloudlab/manifests/` is gitignored (it holds hostnames) and a page names it. Reported as missing, it would fail
    the check on a clean checkout (the workflow's) and pass only where the directory exists.
    """
    import subprocess

    root = tree(
        tmp_path,
        {
            "docs/internal/a.md": "save it under `cloudlab/manifests/`; see `cloudlab/gone/`\n",
            ".gitignore": "cloudlab/manifests/\n",
        },
    )
    subprocess.run(["git", "init", "-q", str(root)], check=True)
    assert [m.path for m in cp.check(root)] == ["cloudlab/gone"]


def test_the_prose_pages_name_only_paths_that_exist():
    assert cp.check(REPO) == []
