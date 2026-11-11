# The readability checks

The source rules of the project are checks that run on a change. Five scripts live here: the comment
check, the abbreviation check (rule 5), the prose check, the paragraph check and the bit-operation
check. The rest is the lint, clang-tidy, with its runner.

The comment check and the abbreviation check read the entries listed in `enabled.py`:

- the directories of `include/` and `src/`;
- the facade (`include/commpass.h`, `include/commpass/`, `src/commpass.cpp`);
- the programs (`examples/*.cpp`) and the protocol cores (`examples/protocols/*.h`);
- the clean programs (`examples/clean/*.h`, `examples/clean/c_*.cpp`);
- the example backends (`examples/backends/`).

The tests under `tests/`, `examples/protocols/tests/` and `examples/clean/tests/` are entries of
their own (`enabled.TEST_ENTRIES`), outside the enabled list.

## The comment check

`check_comments.py` refuses a file without a head comment and a reachable callable without a doc
block, over the entries listed in `enabled.py`. They cover every file of `include/` and `src/`, the
programs, the protocol cores, the clean programs and the example backends. The embedded BPF programs
(`src/xdp/*.c`) are parsed as C. The default run and `--all` name the same files. A gtest body
(`TestBody` of a `*_Test` class) needs no block: the test's name is its documentation. The
entries of the tests are read when named: `--report tests` prints the counts per entry and exits 0.

| rule | what passes |
|---|---|
| a head comment on every file | The first comment after `#pragma once`, the includes and the guards. It is a `/* … */` block or a run of `//` lines, of at least two source lines and followed by a blank line. It says what the file is for, its layer, and what above it uses it. A `/** … */` doc block is not one: clang attaches it to the declaration under it, blank line or not. |
| a doc block on every reachable callable of a header | A `/** … */` (or `///`) comment on each public or protected member (method, constructor, conversion, function template) of a class a reader can name, so not one nested under `private:`. The same on a friend function defined in the class (reached by argument-dependent lookup) and on a free function outside a `detail` or anonymous namespace. A destructor, a member `= default` or `= delete` and a trivial accessor (one `return` of a bare member) need none. Nor does an `override` of a documented virtual: the base's block is its block. An override of an undocumented one inherits nothing. |
| a doc block on every long function of a source file | A definition longer than ten lines carries one. |
| a blank line before a doc block that follows a declaration | A `/** … */` block does not start on the line under a declaration of the same indentation. The formatter spaces definitions and leaves a stack of declarations as it is, so a documented member glued to the one above is refused here. A `///<` trailer is not a block. |

```sh
python3 analysis/readability/check_comments.py            # the enabled entries: the whole scope
python3 analysis/readability/check_comments.py xdp        # one entry, enabled or not (`examples`, `examples/protocols`, `commpass` too)
python3 analysis/readability/check_comments.py --all      # the whole scope by enumeration (the same files)
python3 -m pytest -q analysis/readability                 # its tests (fixtures/)
```

It parses with libclang through the `clang.cindex` of the system interpreter (shipped with `clang`
on Arch, `python3-clang` on Debian and Ubuntu). The uv
environment has no binding, and its pytest run skips `test_check_comments.py` and
`test_check_bit_ops.py`. The check prints one line per finding, `path:line: head-comment: …` or
`path:line: doc-block: <Class::name>` or `path:line: spacing: …`, and exits 1 when there is any. The commit hook
`comment-check` runs it over the staged headers and `.cpp` sources of `include/`, `src/` and
`examples/`. A file of an enabled entry is checked; a test is not. `just check` runs it over every
enabled entry.

The three checks that parse (comments, paragraphs, bit operations) take the binding from
`clang_binding.py`, which makes the binding of clang 18 behave like the current one. Ubuntu 24.04
ships that older binding, and the workflow runs on it. It lacks `Cursor.specialized_template`, and
it has no name for some kinds its own library returns, a `requires` expression among them, where
`Cursor.kind` raises. Its library attaches no doc comment to a function template written with an
`auto` parameter, and gives it no extent: `doc_comment()` reads the text above such a declaration.
`test_clang_binding.py` and `fixtures/abbreviated_template.h` hold the cases.

## The lint

The lint is clang-tidy under one configuration, the root `.clang-tidy`, for the library, the examples and the
tests. Every check that is on is an error. A check that is not worth an error is off, and the file says why,
group by group.

The tests relax three things in a configuration of their own (`tests/.clang-tidy` and the same text under
`examples/protocols/tests/` and `examples/clean/tests/`):

- `readability-magic-numbers` is off: a literal in an expectation is the content of the test.
- Cognitive complexity is counted with `IgnoreMacros`: an `EXPECT_*` expands to a branch.
- `bugprone-unchecked-optional-access` is off: a fixture engages an optional member in its set-up, and the check
  follows one function at a time.

In the library and the examples that last check is on. An optional that the program's own state keeps engaged
is read after an `assert` that says so, which the check understands and a release build drops. An optional
that comes from outside, such as a peer's record, is read after a test that throws by code.

The version of the lint is pinned. The pre-push hook `clang-tidy` installs it from its wheel
(`additional_dependencies` in `.pre-commit-config.yaml`), so a developer's machine and the workflow give one
verdict. `analysis/readability/tidy.py` is the hook's entry:

- It first runs `clang-tidy --verify-config`. A check or an option the lint does not know ends the run. A
  plain run ignores both, so a stale name would stay in the file unseen.
- It lints the units of `build/debug/compile_commands.json` under `src/`, `examples/` and `tests/`, or those
  among the files it is given. A file without a compile command is skipped: a BPF program, the install consumer.
- It runs one clang-tidy process per unit, as many at once as the host has cores. A process reads the
  configuration nearest to its unit.

`just tidy` runs the hook over every file, and `just check` runs `just tidy`. On a push the hook lints the
pushed sources. A header is diagnosed through the units that include it. The header filter of the root names
every header of the tree and leaves out the fetched dependencies under the build directory.

Four things about clang-tidy shape the configuration:

- `readability-identifier-naming` reads its options per file by default (`GetConfigPerFile`). The root sets it
  to `false`: a declaration gets the style of the translation unit, so a header included by a test is judged
  by the tests' configuration.
- The ignored regexps of that check must match the whole identifier, because clang-tidy anchors the value at
  both ends. A prefix is written with `.*`, and an anchor inside the value matches nothing. An alternation is
  grouped in parentheses: ungrouped, the anchors bind to its outer branches only, and a bare middle branch
  (`|iterator|`, `|size|`) exempts any name that merely contains it.
  `test_the_naming_exemptions_match_whole_identifiers` probes both cases.
- The compile commands are g++'s, with the toolchain's `-Werror`. A warning option only g++ knows would be an
  error of clang's own there, so the root passes `-Wno-unknown-warning-option` (`ExtraArgs`). One unit carries
  such an option on Ubuntu 24.04, for a false positive of g++ 13.3.
- A suppression names its check and gives its reason. One that does not fit on its statement's line is a
  `// NOLINTNEXTLINE(check)` line of its own, the reason on the comment line above. The formatter wraps a long
  trailing comment, and a wrapped `NOLINT` no longer sits on the line it silences
  (`test_no_nolint_comment_is_displaced_from_its_statement`).

`test_tidy.py` pins the runner, the hook and the recipe. `test_tidy_configs.py` pins what the tests relax, the
placement of the suppressions and the naming rules.

## Checking a group before its directory is enabled

A new directory can be brought under the comment check and rule 5 group by group. Both take a
directory argument, enabled or not (`check_comments.py backends/udp`,
`check_abbreviations.py backends/udp`). When the last group is done the directory joins
`enabled.py`. The lint needs no such step: it reads every unit of the compile database.

What the checks cannot judge (whether a comment is true, whether a name is the right one) is left
to the reviewer, file by file.

## The prose check

`check_prose.py` reads the comments, doc blocks and pages of its scope (`hygiene_scope.SCOPE`: the
library, the examples, the tests, the tooling, the plays, the CMake files, the pages). It refuses
the mechanical tells of machine-written prose, one sentence at a time. Code and string literals are
never read, and a code span is one word. Each doc tag line (`\param`, `\return`, the throws tag) is
a sentence of its own.

| rule | what fails |
|---|---|
| `dash` | `—`, `–` or ` -- ` used as punctuation (`--flag` and a code span do not count) |
| `history` | a reference to the record of the overhaul: a numbered phase, a ruling number (`R12`), `part A`, `parity 3`, `readability 2`, `offload readiness`, an audit or review id (`F-10.6`, `I-2`, `X-3`, `G7`). Also a document of the record (`cleanup spec`) and a numbered milestone |
| `length` | more than 30 words |
| `nesting` | a parenthesis inside a parenthesis |
| `possessive` | three or more possessives in one sentence |
| `throws` | a `\throws` line not of the form "\throws `XError` (`code`)", or `\throw` |
| `triple-slash` | three or more `///` lines in a row in a C or C++ file (the one style: `/** */` blocks, `///<` trailers) |
| `line-number` | `file.ext:123` in a page of `docs/internal/` (positions rot; a page names files and symbols) |

```sh
python3 analysis/readability/check_prose.py                 # the scope: exit 1 on a finding in an enforced entry
python3 analysis/readability/check_prose.py --report        # one line per top-level directory with its counts by rule
python3 analysis/readability/check_prose.py include/net     # a directory or a file
```

A finding fails the run when `hygiene_scope.PROSE_ENFORCED` names its file. An entry names files
by a path prefix, by the file itself, or by a pattern whose `*` stays within one path component.
`examples/*.cpp` would name the programs and leave `examples/protocols/tests/` out. The list is
the whole scope, so a finding anywhere fails the run. The scope is the library, the examples, the
tests, the tooling, the plays, the presets, the build and config files and every page.
`HYGIENE_PROSE_ENFORCED` in the environment narrows the list for the tests. A file git ignores (a
generated inventory) is not read below a directory, and `EXCLUDED` names the frozen and generated
text the checks skip. The hook names files one by one, so its `exclude` pattern repeats those
exclusions; a test keeps the two in step.

In a preset (`cloudlab/presets/**.json`) the check reads three string fields, `description`,
`use_for` and `served`: they are what the presets page and a generated inventory show.

The pages are read outside their fences and headings, a list item and a table cell each on its own.
The docstrings of a Python file are read and its other strings are not. The hook `prose-check` runs
the check on every staged file of the types the scope reads. `just check` runs both modes.
`test_check_prose.py` runs it over the fixtures under `fixtures/prose/`, which hold every tell once
beside its look-alike.

## The paragraph check

`check_paragraphs.py` refuses a function body with more than 25 lines in a row and no blank line
between them. A body reads as steps with a blank line between them. The formatter separates
definitions, but it cannot space the inside of a body: only a person knows where a step ends.

Every line between the braces counts, comments included: a comment does not separate two steps for
the eye. Two kinds of line are skipped, neither counted nor ending a run. A `case` or `default`
line is one, because a `switch` of one-line cases is a table and reads best tight. A line inside a
string literal that spans several lines is the other, because a blank line there would change the
text. A lambda is read with the function around it. A declaration outside a function is not a body.

```sh
python3 analysis/readability/check_paragraphs.py                 # the enabled entries and the tests: exit 1 on a finding
python3 analysis/readability/check_paragraphs.py src/runtime/loop.cpp tests   # files or entries
```

The files are parsed through libclang, as the comment check parses them, four at a time. The check
prints one line per finding, `path:line: paragraph: N lines without a blank line in <name>`, where
the line is the first of the run. The hook `paragraph-check` runs it on every staged header and
source in one invocation. `just check` runs it once over the tree and skips the hook's whole-tree
pass. `test_check_paragraphs.py` holds its tests.

## The bit-operation check

`check_bit_ops.py` walks the tree of every header and `.cpp` source of `include/`, `src/`,
`examples/` and `tests/` through libclang. A text match cannot tell a shift from a stream insertion
or a template closer. The check finds every integer `<<`, `>>`, `^`, `&`, `|`, `~` (the compound
forms too). It also finds every multiplication by an integer literal outside the magic-number list
(0, 1, 2 and the powers of two to 4096). An operation passes when a comment sits on its line or the
line above, or when the function around it carries a doc block. A `bool` or an enum operand is not
an integer here, and `&x` takes an address. The check prints one line per finding,
`path:line: bit-op: <operator> without a comment or a documented function`.

An operation is judged where its operator is written. One inside the argument of a macro counts
like any other, and an expectation of a test is such an argument. Where the macro expands, the
operator is found by its tokens, because the extents of its cursor collapse onto the macro's name.
An operation that a macro of another header brings (the mask under `WIFEXITED`) is written there
and is not a finding.
The tests are parsed with gtest's headers where a build tree has fetched them
(`build/debug/_deps`), so a machine without gtest installed reads an expectation as the same
macro. The parse path also holds the directories whose headers a test or a program includes by
their bare name: `tests/support/`, `examples/protocols/`, `examples/clean/`, `examples/backends/`.
`fixtures/bit_ops/macro_argument.h` holds the cases.

```sh
python3 analysis/readability/check_bit_ops.py                 # the four code directories: exit 1 on an enforced finding
python3 analysis/readability/check_bit_ops.py --report        # counts per top-level directory, the same exit code
python3 analysis/readability/check_bit_ops.py src/net         # a directory or a file
```

A finding fails the run when `hygiene_scope.BIT_OPS_ENFORCED` names its file, the way the prose
check reads its list. `HYGIENE_BIT_OPS_ENFORCED` in the environment overrides the list for the
tests. The hook `bit-op-check` runs the check on every staged header and source, one invocation at
a time (`require_serial`). A parse holds 240 to 350 MB and the pool is bounded to four workers. One
invocation per core, as pre-commit runs a hook by default, multiplies that sixteenfold and fills
the host. `just check` runs the check once, in report mode, which prints the counts and exits by
the enforced list. It skips the whole-tree pass of the hook (`SKIP=bit-op-check`).
`test_check_bit_ops.py` runs it over `fixtures/bit_ops/` (explained, unexplained, look-alikes).
