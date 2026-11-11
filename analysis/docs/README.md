# analysis/docs

The docs-path check: every path a prose page names exists.

Pages: `docs/internal/**/*.md`, `AGENTS.md`, `README.md`, `cloudlab/README.md`,
`ansible/README.md`, `ansible/roles/*/README.md`, `analysis/*/README.md`.

A path is a backtick token with a slash whose first segment is a top-level entry
of the tree, or the path of a GitHub link to this repository. How a token is read:

- a `:line` or `:line-line` suffix and a trailing slash are dropped;
- a glob, a brace list or a qualified name (`src/commpass.cpp::run`) is not a path;
- a token with a hidden component (`vm/.vagrant/…`, present on some machines only) is not a path either;
- a path is tried from the root, then relative to the page's directory;
- `examples/<name>` is the program built from `examples/<name>.cpp`.

```
python3 analysis/docs/check_paths.py            # exit 1 with one line per missing path
python3 analysis/docs/check_paths.py --format json
```

Runs in `just check` and as the pre-commit hook `docs-paths` on every commit
that touches a Markdown file. Tests: `uv --project cloudlab run pytest analysis/docs`.
`test_agents_map.py` checks AGENTS.md's layout block and canonical map against
the tree the same way.

The other tests of this directory pin what the pages must say:

- `test_vocabulary.py`: the words the pages retired stay out of them.
- `test_tests_page.py`: every test file has its row on `docs/internal/reference/tests.md`.
- `analysis/readability/test_api_coverage.py`: every public member of `Commpass` is
  written in a code span or a code block of `docs/internal/api.md`. So is every
  field of the three option structs: of the instance, of the system configuration
  and of a register. The names are read from the headers through libclang, so the
  test lives beside the comment check and runs under the system interpreter.
- `test_coverage.py`, the recipes: every recipe of the `justfile` is on
  `ansible/README.md` as `just <recipe>`. The recipes of a change are on the build
  page too, and the `vm-*` recipes on the VM page.
- `test_coverage.py`, the programs: every program under `examples/` is on
  `docs/internal/examples.md`.
- `test_coverage.py`, the records: every record prefix the programs print is on
  `docs/internal/reference/records.md`, and so is every key of every record.
- `test_coverage.py`, the signatures: every statement of a `cpp` block of
  `docs/internal/api.md` is a declaration of a header under `include/`, white space
  and comments aside. The usage examples of the page are listed in the test.

A new member, option, recipe, program or record without its line on the page fails
the matching test.

A path `.gitignore` excludes (`cloudlab/manifests/`, the inventories) is absent
on a clean checkout by design, and the pages that say where to put it name it.
`check_paths.py` asks `git check-ignore` (the path and the path as a directory)
and does not report it. Without that the check passes only on a checkout that
holds the directory.

`test_private_paths.py` reads every tracked file. None names a place only one
machine has: the directory of design documents that git ignores, a home
directory, a personal archive of results. `.gitignore` names the ignored
directory, as it must.

`test_workflow_container.py` keeps the container of `just check-ubuntu`
(`tools/ci/Dockerfile`) the workflow's: the runner's release, the same packages.
