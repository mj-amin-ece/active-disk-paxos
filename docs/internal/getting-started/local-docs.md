# Browse the docs locally

!!! info "Source of truth"
    [`mkdocs.yml`](https://github.com/swystems/commpass/blob/main/mkdocs.yml)
    (the configuration and the navigation) and
    [`docs/internal/requirements.txt`](https://github.com/swystems/commpass/blob/main/docs/internal/requirements.txt)
    (the packages).
    [`Doxyfile`](https://github.com/swystems/commpass/blob/main/Doxyfile)
    (the API reference from the headers).

The site is built with [MkDocs](https://www.mkdocs.org/) and the
[Material](https://squidfunk.github.io/mkdocs-material/) theme.
[`mkdocs.yml`](https://github.com/swystems/commpass/blob/main/mkdocs.yml) at the repository root sets `docs_dir` to `docs/internal`.

## Install the doc dependencies

A virtual environment keeps the packages out of the system Python:

```sh
python3 -m venv .venv
. .venv/bin/activate
pip install -r docs/internal/requirements.txt
```

The file pins three packages:

```
mkdocs>=1.6,<2
mkdocs-material>=9.5,<10
pymdown-extensions>=10,<11
```

## Serve

```sh
mkdocs serve
# http://127.0.0.1:8000/
```

The server rebuilds the site and reloads the browser when a page changes.

## Build a static site

```sh
mkdocs build              # static HTML in site/
mkdocs build --strict     # a warning fails the build
```

`site/` is in `.gitignore`.
`just check` runs the strict build.
The strict build fails on a link to a missing page and on a `nav` entry that names a missing file.
It also fails on a link to a missing anchor, because `mkdocs.yml` raises the anchor validation to a warning.

## The API reference from the headers

The public headers carry a doc block on every declaration.
[Doxygen](https://www.doxygen.nl/) renders them as a reference of every class, function and option of `include/`:

```sh
just doxygen              # HTML in build/doxygen/html, starting at index.html
```

The recipe needs `doxygen` on `PATH` and nothing else: the reference has no graphs.
It lists every public declaration and leaves the private members out.
What doxygen could not resolve is printed at the end and kept in `build/doxygen/warnings.log`.
A `\param` that names no parameter is reported there.
`build/` is in `.gitignore`.

This site explains the design, and [API reference](../api.md) is its page on the `Commpass` class.
The doxygen reference is the complete list, generated from the code.

## Add a page {#add-a-new-page}

1. Create the Markdown file under `docs/internal/<section>/`.
2. Add it to the `nav:` block of `mkdocs.yml` by hand.
   MkDocs reports a page outside `nav` at the info level only, so the strict build does not catch it.
3. Add its line to the index page of its section.
4. When the page describes code, start it with a "Source of truth" block that names the files.
5. Add its row to the canonical docs map in `AGENTS.md`.

The pre-commit hooks `prose-check` and `docs-paths` read every page.
[Build & test → Lint and format](build-and-test.md#lint-and-format) lists the hooks.

## Markdown features available

`mkdocs.yml` turns these extensions on:

- [`admonition`](https://squidfunk.github.io/mkdocs-material/reference/admonitions/) and
  [`pymdownx.details`](https://squidfunk.github.io/mkdocs-material/reference/admonitions/#collapsible-blocks):
  the callouts (`!!! note`, `!!! warning`) and their collapsible form (`???`).
- [`pymdownx.tabbed`](https://squidfunk.github.io/mkdocs-material/reference/content-tabs/):
  content tabs (`=== "Tab"`).
- [`pymdownx.superfences`](https://squidfunk.github.io/mkdocs-material/reference/code-blocks/) and `pymdownx.highlight`:
  fenced code blocks with a language.
- [`tables`](https://python-markdown.github.io/extensions/tables/): pipe tables.
- `attr_list`: attributes on an element, such as an explicit anchor `{#name}` on a heading.
- `md_in_html`: Markdown inside an HTML block.
- `toc` with `permalink`: a link beside every heading.

The theme adds a copy button and annotations to the code blocks (`content.code.copy`, `content.code.annotate`).
Its feature `toc.integrate` puts a page's table of contents into the left navigation.
Use these and add no other visual convention.
