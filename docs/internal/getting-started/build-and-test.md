# Build & test

!!! info "Source of truth"
    [`CMakePresets.json`](https://github.com/swystems/commpass/blob/main/CMakePresets.json),
    [`build_debug.sh`](https://github.com/swystems/commpass/blob/main/build_debug.sh),
    [`build_release.sh`](https://github.com/swystems/commpass/blob/main/build_release.sh),
    [`CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/CMakeLists.txt),
    [`tests/CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/tests/CMakeLists.txt),
    [`examples/CMakeLists.txt`](https://github.com/swystems/commpass/blob/main/examples/CMakeLists.txt).

## CMake presets

[`CMakePresets.json`](https://github.com/swystems/commpass/blob/main/CMakePresets.json)
defines the configure, build and test presets.
They all reuse
[`toolchain.cmake`](https://github.com/swystems/commpass/blob/main/toolchain.cmake),
generate for Ninja and write into `build/<preset>/`:

| Preset    | Build type | Flags added                                            | When to use                                        |
|-----------|------------|--------------------------------------------------------|----------------------------------------------------|
| `debug`   | Debug      | `-O0 -g`                                               | Day-to-day work.                                   |
| `release` | Release    | `-O3`                                                  | Performance numbers and deployments.               |
| `profile` | Release    | `-O3 -g -fno-omit-frame-pointer`                       | The release code with symbols and frame pointers, for `perf`. |
| `asan`    | Debug      | `-fsanitize=address,undefined -fno-omit-frame-pointer` | Memory-safety and undefined-behaviour hunts.       |
| `tsan`    | Debug      | `-fsanitize=thread -fno-omit-frame-pointer`            | Data-race hunts. It cannot be combined with ASan.  |
| `ubsan`   | Debug      | `-fsanitize=undefined -fno-omit-frame-pointer`         | Undefined behaviour only.                          |

```sh
cmake --preset debug          # configure (build/debug/)
cmake --build --preset debug  # compile (parallel)
ctest --preset debug          # run tests
```

The toolchain always adds `-Wall -Wextra -Wpedantic -Werror`, so any new warning is a build failure.
Every preset emits `build/<preset>/compile_commands.json`, which clang-tidy and clangd consume.
The build links with `mold` when it is installed, except under the `tsan` preset.

## Build scripts

Two thin wrappers run the `debug` and `release` presets:

=== "Debug"

    ```sh
    ./build_debug.sh
    ```

    It runs `cmake --preset debug`, then `cmake --build --preset debug`.
    A Debug build names the library `libcommpassd.a`: the `d` suffix comes from `CMAKE_DEBUG_POSTFIX`.

=== "Release"

    ```sh
    ./build_release.sh
    ```

    It runs `cmake --preset release`, then `cmake --build --preset release`.

The `justfile` has both builds as recipes.
`just local-debug` runs `cmake --preset debug`, then `cmake --build --preset debug -j`.
`just local-release` runs the same two commands with the `release` preset.

## Plain CMake

If you prefer not to use presets:

```sh
cmake -S . -B build \
      -DCMAKE_BUILD_TYPE=Debug \
      --toolchain=toolchain.cmake
cmake --build build -j
```

The CMake project name is `commpass`.
It builds one static library with the alias `commpass::commpass`.
The target carries the public headers from `include/` and a `PUBLIC cxx_std_23` compile feature.

## What gets built

| Output                                       | Purpose                                                   |
|----------------------------------------------|-----------------------------------------------------------|
| `build/<preset>/libcommpass.a`               | The static library, alias `commpass::commpass`. A Debug build names it `libcommpassd.a`. |
| `build/<preset>/examples/<name>`             | One binary per `.cpp` file directly under [`examples/`](https://github.com/swystems/commpass/tree/main/examples). |
| `build/<preset>/examples/clean/c_*`          | One binary per `c_*.cpp` file under `examples/clean/`.    |
| `build/<preset>/examples/backends/libcommpass_io_uring.a` | The io_uring example backend from `examples/backends/io_uring/`, built when liburing is found. A Debug build adds the `d` suffix. The examples link it and register it. |
| `build/<preset>/tests/commpass_test`         | The unit tests of the library from `tests/unit/`, label `unit`. They need no root and no NIC. |
| `build/<preset>/tests/commpass_privileged_test` | The tests from `tests/privileged/` that need root or a NIC, label `privileged`. |
| `build/<preset>/examples/protocols/commpass_protocols_test` | The tests of the protocol cores and the short programs, label `protocols`. |
| `build/<preset>/compile_commands.json`       | The compilation database for clang-tidy and clangd.       |

The cache variable `COMMPASS_IO_URING` decides the io_uring example backend.
`AUTO`, the default, probes for liburing on every configure.
`OFF` leaves the backend out.
`ON` fails the configure when liburing is missing, and the message says so.

## Run the tests

```sh
ctest --preset debug                  # every binary; the privileged tests skip without root
ctest --preset debug -L unit          # one label: unit | privileged | protocols
ctest --preset debug --verbose        # print individual cases
./build/debug/tests/commpass_test     # invoke a binary directly (gtest flags work)
```

`just test` runs `ctest --preset debug --output-on-failure`.
It builds nothing, so build the `debug` preset first.

The tests are three binaries, split by what a test needs.
Under each binary's directory the tests sit by area, the layer of the file under test.
The tests of `Commpass` itself sit under `facade`.
[Reference → Tests](../reference/tests.md) is the canonical page.
It lists every test file with what it covers and gives the rules for where a test goes.
It also says how the binaries run on the VM with `just vm-test` and on the first node of each CloudLab tier.

## The out-of-tree consumer

The test `install_consumer` has the label `unit` and runs `tools/install_consumer.sh`.
The script installs the configured build into a `mktemp` prefix.
It then configures `tests/install/` against that prefix with `find_package(commpass CONFIG)` and runs the program.
With liburing on the host it also builds and runs `plugin`.
That program compiles the sources of the io_uring example backend against the installed package and registers the backend.
The test is registered only for a build without a sanitizer, because a plain consumer cannot link an instrumented archive.

The system dependencies of the library are pkg-config imported targets, linked `PUBLIC`:
`PkgConfig::LIBBPF`, `PkgConfig::LIBXDP`, `PkgConfig::LIBIBVERBS` and `PkgConfig::LIBCGROUP`.
The public headers name their types, so `pkg-config` is a build dependency.
The globs over `src/` and `include/` use `CONFIGURE_DEPENDS`, so a new library file is picked up at the next build.
The globs over the tests do not: re-run the configure step for a new test file.

## The multi-process smoke

A Google Test binary forks its own second process when a test needs one.
The smoke script instead runs a real example binary as two OS processes on one host.
It exercises the identity by IP and port that co-located processes rest on:

```sh
sudo tools/two_proc_smoke.sh          # BUILD_PRESET / IFACE / IP / OPS / WARMUP override the defaults
sudo ctest --preset debug -R two_proc_smoke   # the same, as the ctest tests (label privileged; skipped without root)
```

It runs two `examples/abd_ycsb` processes over the loopback, on ports 13301 and 13302 by default.
It runs them in two splits.
In the first the member only serves, which is what
[`ansible/commpass/abd_ycsb.yaml`](https://github.com/swystems/commpass/blob/main/ansible/commpass/abd_ycsb.yaml)
does on a cluster.
In the second both processes generate load.
The script checks the `DSM-RESULT` lines, the roles and ports they carry, and the latency dump of each process.
It exits non-zero when any check fails.
Run it before spending cluster time on the play.

## Build a single example

CMake creates one target per example, named after the file stem:

```sh
cmake --build --preset debug --target cron   # build only build/debug/examples/cron
```

See [Examples](../examples.md) for what each binary does and how to invoke it.
Some need command-line arguments and a multi-node cluster.

## Lint and format

`-Werror` catches compile-time problems.
Everything else is wired through [`pre-commit`](https://pre-commit.com):

```sh
pre-commit install --install-hooks                      # the commit hooks and the push hook, once per clone

pre-commit run --all-files                              # whitespace, the formatters, ruff, shellcheck, the checks
just tidy                                               # the lint, over every unit
just check                                              # everything a change must pass
just check-ubuntu                                       # the check, in a container of the workflow's environment
just push                                               # just check, then git push
```

That one command installs the hooks of both stages, because `.pre-commit-config.yaml` names them in `default_install_hook_types`.

The format is the one of `.clang-format`: the LLVM style at 120 columns, with an indent of two and right pointer alignment.
Every body sits on its own lines, except a one-line accessor inside its class and a one-line lambda passed as an argument.
A blank line separates definitions.
Trailing comments are re-flowed at the limit, and string literals are never split.
The includes of a file are three sorted blocks, a blank line apart: its own header, the project's headers, then the system's and the libraries'.
The hook pins the formatter's version, and that version decides the layout: an editor with another release may differ by a line.
`.clang-format` holds only what differs from the LLVM style.
The two commits that formatted the whole tree are listed in `.git-blame-ignore-revs`.
One setting per clone makes `git blame` skip it:

```sh
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

The Python of the tooling is formatted and linted by ruff through the hooks.
`ruff.toml` at the root sets 120 columns, Python 3.12 and fourteen rule families, with E501 off: the style, the idiom and the likely bugs.
The shell scripts are checked by shellcheck through its hook, and every `CMakeLists.txt` by cmake-format and cmake-lint.
The size hook holds every added file to 500 KB, except the papers under `algos/`, the two built reports `report/adp_report.pdf` and `report/short/adp_report.pdf`, and the presentation under `report/slides/`.

The local hooks of the pre-commit stage are these:

| Hook | What it runs |
|---|---|
| `layering` | `analysis/layering/check_includes.py`, the include-layer check, on a commit that touches `include/` or `src/`. See [Internals → Layers](../internals/index.md#layers). |
| `comment-check` | `analysis/readability/check_comments.py`, the comment check over `include/`, `src/` and `examples/`. |
| `exception-map` | `analysis/exceptions/check_map.py`, which regenerates the exception map and compares it with the committed page. |
| `prose-check` | `analysis/readability/check_prose.py`, the prose rules for comments and pages. |
| `bit-op-check` | `analysis/readability/check_bit_ops.py`, the check of the bit operations. |
| `paragraph-check` | `analysis/readability/check_paragraphs.py`, which refuses a function body with more than 25 lines in a row and no blank line. |
| `docs-paths` | `analysis/docs/check_paths.py`, which checks that every path a page names exists. |

The commit hooks run at a commit and not again at a push.
The push stage holds one hook, `clang-tidy`, which lints the pushed sources that have a compile command, in parallel.
It reads `build/debug/compile_commands.json`, so configure the `debug` preset first.

The whole check is not a push hook, for a reason of order.
git connects to the remote before it runs a push hook.
The remote closes a connection that stays idle for the check's minutes.
`just push` runs `just check` first and then pushes, without the hooks the check has just run.
The workflow runs the check again on the pull request.

### The lint

The lint is clang-tidy under the root `.clang-tidy`, for the library, the examples and the tests.
Every check that is on is an error, so a clean run prints nothing.
A check that is off has its reason in the file.
The tests relax three checks in a configuration of their own.

The hook installs the lint from its wheel at the version `.pre-commit-config.yaml` pins.
A developer's machine and the workflow therefore give the same verdict, whatever clang-tidy the system has.
`just tidy` runs the hook over every unit of the tree, which takes a few minutes on a workstation:

```sh
cmake --preset debug                 # once: the lint reads build/debug/compile_commands.json
just tidy                            # every unit, with the pinned clang-tidy
python3 analysis/readability/tidy.py src/runtime/loop.cpp   # one unit, with the clang-tidy on PATH
```

A finding is fixed, or the line carries a `NOLINT` with the check's name and the reason.

### What runs on a change

`just check` runs these steps in order:

1. It configures and builds the `debug`, `asan` and `release` presets.
2. It runs `ctest` under `debug` and `asan`, where the privileged tests skip without root.
3. It runs `mkdocs build --strict`.
4. It runs the pre-commit hooks over all files, except `bit-op-check` and `paragraph-check`: steps 7 and 8 run those two checks once over the tree.
5. It validates the CloudLab presets, type-checks the CloudLab tooling and runs the tests under `cloudlab/tests` and `analysis`.
6. It runs the throw census with `--check`, the exception map check, the include-layer check and the docs-path check.
7. It runs the comment check, the paragraph check and the prose check.
8. It prints the reports of the prose, bit-operation and abbreviation checks.
9. It runs the tests under `analysis/readability`.
10. It runs `just tidy`, the lint over every unit of the tree.

The GitHub workflow `.github/workflows/check.yml` runs `just check` on every pull request, on Ubuntu 24.04.

That release's tools are older than a developer's.
Its clang binding is the one of clang 18, its compiler is g++ 13.3, and it has no liburing unless one installs it.
A check that passes on a workstation can fail there.
`just check-ubuntu` runs the check in a container of that environment before a pull request does.
`tools/ci/Dockerfile` is the runner's release with the workflow's packages, and a test keeps the two lists the same.
The recipe clones HEAD inside the container, so what is not committed is not checked.
It runs every line of `just check` whatever the others did and prints how each ended.
The logs land in `build/ci/`, one file per step.
It needs docker, and its first run builds the image and the three presets.
[`analysis/readability/README.md`](https://github.com/swystems/commpass/blob/main/analysis/readability/README.md)
describes the comment check and the lint.

`just vm-check [regex]` is the gate that needs the VM.
It syncs and builds the tree on the nodes, then runs every test as root on VM node1 under `debug` and `asan`.
With a regex it also runs the matching VM matrix cells and writes them to `.matrix/vm/check.md`.
`just vm-cells <regex>` runs the cells alone.

The `justfile` reads a `local.just` at the root when there is one. git ignores that file: it is the place for recipes of your own.

The configurations live at the repo root:
[`.clang-format`](https://github.com/swystems/commpass/blob/main/.clang-format),
[`.clang-tidy`](https://github.com/swystems/commpass/blob/main/.clang-tidy),
[`.cmake-format.yaml`](https://github.com/swystems/commpass/blob/main/.cmake-format.yaml),
[`.editorconfig`](https://github.com/swystems/commpass/blob/main/.editorconfig).

## Clean

The build scripts never clean automatically. To start fresh:

```sh
rm -rf build
./build_debug.sh
```

`build*/` is in [`.gitignore`](https://github.com/swystems/commpass/blob/main/.gitignore).
So are the MkDocs `site/` output and `CMakeUserPresets.json`, the per-developer overlay of `CMakePresets.json`.

## Next

- [Browse the docs](local-docs.md) locally with `mkdocs serve`.
- [Examples](../examples.md) lists what each example demonstrates.
