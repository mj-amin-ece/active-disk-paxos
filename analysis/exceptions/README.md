# analysis/exceptions

The throw census and the exception map it generates.

`census.py` lists every `throw` under `include/` and `src/` with its file,
line, type, error code and message literal (or "built at the site" when the
message is an expression). Every throw of the library is a `ConfigError`, an
`EnvironmentError` or a `LogicError` with an `ErrorCode` from
`include/utils/error.h`. The codes' names come from `to_string` there, nothing
is mirrored by hand. A comment line is never a throw; a bare `throw;` is listed
as a rethrow and is never untyped.

```
python3 analysis/exceptions/census.py                 # markdown table
python3 analysis/exceptions/census.py --format json
python3 analysis/exceptions/census.py --check         # exit 1 with one line per untyped throw
```

The exception map (`docs/internal/internals/exceptions.md`) is **generated**.
Its content, in order:

- one section per class, one subsection per code with the **when** and the
  **do** of its doc comment and the sites that throw it. The comment is read
  across the lines the formatter wraps it onto. A site is a file and the
  message it gives, with no line number: a position moves with every edit
  above it, and the message finds the site;
- the conditions that do not throw (`conditions.md`, copied verbatim: the
  counters of `Backend::stats()`);
- how to handle.

To add a code: add the enumerator to `error.h` in its group with a comment of
the shape `///< <when>. Do: <what to do>.` and its `case` in `to_string`, throw
it, then regenerate:

```
python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md
```

`check_map.py` runs the untyped check, then regenerates the map in memory and
diffs it against the committed page. It runs in `just check` and as the
pre-commit hook `exception-map`, and
`test_the_committed_map_is_the_generated_one` pins the tree.

```
python3 analysis/exceptions/check_map.py              # exit 1 with the diff when the page is stale
```

What the census does not see, being a line-oriented scan of `throw` statements:

- a throw whose code is chosen at run time: `throw ConfigError(cond ? A : B, …)`
  is listed under the first code named;
- a function that *builds* and returns an exception for a caller to throw: it
  is listed at the `throw` site, with "built at the site" for the message;
- a `throw` inside a macro or a template whose instantiations differ: one site,
  whatever the instantiations;
- the conditions that never unwind: `conditions.md` lists them by hand, since
  the census cannot derive a counter from a `throw`.

None of these exists in the tree today beyond the counters. A new one is a
reason to extend the census, not to trust the page.

Tests: `uv --project cloudlab run pytest analysis/exceptions`.
