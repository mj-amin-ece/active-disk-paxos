# AGENTS.md

The operational guide for coding agents working in this repository, in the
[agents.md](https://agents.md/) format. Keep this file short and link out for detail.

## Project overview

commpass is a C++23 framework for distributed-coordination algorithms over kernel-bypass
networking (UDP, AF_XDP, RDMA). The library is one static archive, `libcommpass.a`, behind the
CMake target `commpass::commpass`. A Debug build names the archive `libcommpassd.a`. The public
entry point is the `commpass::Commpass` class in [`include/commpass.h`](include/commpass.h).

Read [`docs/internal/index.md`](docs/internal/index.md) for the human overview. This file is for
you.

## Repository layout

```
include/        Public headers (umbrella: commpass.h) in nine include layers, checked by analysis/layering
src/            Library implementation, mirroring include/; src/xdp/*.c are the embedded BPF programs (the probe, the dispatcher, the AF_XDP redirect), compiled at build time
examples/       One program per .cpp file, built as build/<preset>/examples/<name>
examples/protocols/  The protocol cores and the shared headers of the examples (header-only target commpass_protocols), with their tests
examples/backends/   The example backends: io_uring/ is UDP over a ring, built from the installed headers and registered by the program (target commpass_io_uring, built when liburing is found)
examples/clean/      The short programs of the paper on the current API (c_abd, c_vr, the four detector programs, the harness headers), built as build/<preset>/examples/clean/c_*; their tests join the protocols test binary
tests/          Google Test suites: unit/<area>/ (commpass_test) and privileged/<area>/ (commpass_privileged_test, root or a NIC), the area being the layer under test; support/ (shared headers); install/ (the out-of-tree consumer)
tools/          Scripts the tests and the plays call: the two-process smoke, the install consumer, the killer of the killed-replica cells; ci/ is the container of the workflow's environment behind `just check-ubuntu`
cmake/          The package config template (find_package(commpass CONFIG)) and the script that embeds the BPF objects
algos/          Research pseudocode and PDFs (READ-ONLY reference)
analysis/       The measurement and check tooling (loc: the lines-of-code count behind the paper; exceptions: the throw census and the exception map; layering: the include-layer check; docs: the docs-path check; milestone: the milestone scripts of a hardware tier and, under figures/, the campaign of the paper's figures; readability: the comment, paragraph, prose, bit-operation and abbreviation checks and the lint's runner; adp: the Active Disk Paxos campaign of the group project; dp: the Disk Paxos bonus of the group project)
cloudlab/       The CloudLab profile, the presets, the inventory generator, the scenario matrix and its comparison (cloudlab/README.md); a tier's matrix file goes under .matrix/baselines/, which git ignores
ansible/        The plays (commpass/, electrode/), the roles (roles/), the inventories (ansible/README.md)
report/         The report of the group project (Active Disk Paxos): adp_report.tex, its results sections and make_tables.py, which writes generated/ and figures/ from the campaign's CSV; short/ holds the 5-page report; slides/ holds the final presentation (ADP_commpass_presentation.pdf) and a Beamer version with speaker notes
results/        The result files of the group project's campaign (results/adp/<tier>/), and the CSV the report reads; the per-point latency dumps are ignored by git
justfile        The task runner: `just` lists the recipes (just check, just vm-check, the CloudLab and VM recipes). It reads a `local.just` beside it when there is one: a developer's own recipes, which git ignores
vm/             The Vagrantfile of the four-node test cluster, provisioned by ansible/commpass/prepare.yaml with vm: true
docs/internal/  The MkDocs site (mkdocs.yml at the repo root, docs_dir: docs/internal)
.github/        The workflow that runs `just check` on a pull request (check.yml)
build_*.sh      Convenience scripts wrapping the debug and release presets
toolchain.cmake The pinned compiler and its flags (g++-13, -Werror)
ruff.toml       The Python of the tooling under ruff: 120 columns, Python 3.12, fourteen rule families (the file names them)
Doxyfile        The doxygen configuration: `just doxygen` renders the API reference of include/ into build/doxygen/html
CMakeLists.txt  The build entry: the library, the embedded BPF programs, the install and export set, the examples/ and tests/ subdirectories
DS_PROJECT.md   The distributed systems 26/27 course project: the assignment, and the way from a laptop to the groups' CloudLab clusters
```

## Canonical docs map

Each topic has exactly one canonical file. Update that file in the same change as the code it
describes. Other mentions link to it and do not duplicate it.

| Topic | Canonical doc | Source of truth (code) |
|---|---|---|
| Repo overview, navigation | [`docs/internal/index.md`](docs/internal/index.md) | none |
| Install, build, test, browse docs | [`docs/internal/getting-started/`](docs/internal/getting-started/index.md) | `CMakePresets.json`, `build_*.sh`, `CMakeLists.txt`, `tests/CMakeLists.txt` |
| Two processes on one host (the second step) | [`docs/internal/getting-started/two-processes.md`](docs/internal/getting-started/two-processes.md) | `examples/abd_classic.cpp`, `examples/pingpong.cpp` (`--pair`), `include/system/peer_list.h`, `tools/two_proc_smoke.sh` |
| Troubleshooting (what a failed start prints) | [`docs/internal/getting-started/troubleshooting.md`](docs/internal/getting-started/troubleshooting.md) | `include/utils/error.h`, the throw sites of the messages the page quotes (its source-of-truth block lists them) |
| Programming model overview | [`docs/internal/programming-model/index.md`](docs/internal/programming-model/index.md) | `include/commpass.h`, `include/runtime/actions/routine_table.h` |
| Lifecycle (`init`, `run`, discovery) | [`docs/internal/programming-model/lifecycle.md`](docs/internal/programming-model/lifecycle.md) | `include/commpass.h`, `src/commpass.cpp`, `include/discovery/*`, `src/discovery/*` |
| Backends | [`docs/internal/programming-model/backends.md`](docs/internal/programming-model/backends.md) | `include/backends/` |
| Communication primitives and routines (`send`, `multicast`, `receive`; `ack`, `quorum`) | [`docs/internal/programming-model/communication.md`](docs/internal/programming-model/communication.md) | `include/runtime/actions/*.h`, `include/meta/lambda.h` |
| Kernel-side routines (`receive_kernel`, `ack_kernel`, `quorum_kernel`, `timeout_kernel`) | [`docs/internal/programming-model/kernel-actions.md`](docs/internal/programming-model/kernel-actions.md) | `include/xdp/programs/subprogs/*` |
| Timers (`cron`, `timeout`, `Policy`) | [`docs/internal/programming-model/timers.md`](docs/internal/programming-model/timers.md) | `include/runtime/async/*.h`, `include/utils/policy.h` |
| Shared `State`, `create_state<T>` | [`docs/internal/programming-model/state.md`](docs/internal/programming-model/state.md) | `include/meta/state.h`, `include/mem/state_memory.h`, `include/xdp/state_map.h` |
| Registers (the shared-memory model) | [`docs/internal/programming-model/registers.md`](docs/internal/programming-model/registers.md) | `include/runtime/registers/*`, `src/runtime/registers/*`, `examples/protocols/abd*_core.h`, `Commpass::create_register` |
| Condition / Update DSL | [`docs/internal/programming-model/dsl.md`](docs/internal/programming-model/dsl.md) | `include/meta/{condition,update,expression}.h` |
| System configuration (`Options`, the isolation levels, the waits) | [`docs/internal/programming-model/system-configuration.md`](docs/internal/programming-model/system-configuration.md) | `include/commpass/options.h`, `include/system/cpu/placement.h` |
| `Commpass` class API signatures | [`docs/internal/api.md`](docs/internal/api.md) | `include/commpass.h`, `include/commpass/options.h` |
| Examples overview | [`docs/internal/examples.md`](docs/internal/examples.md) | `examples/*.cpp` |
| Buffers, `BufferedArena` | [`docs/internal/internals/memory.md`](docs/internal/internals/memory.md) | `include/mem/` |
| Network types (frame, packet, socket, headers, addresses) | [`docs/internal/internals/net.md`](docs/internal/internals/net.md) | `include/net/{frame,packet,socket}.h`, `include/net/header/`, `include/net/address/` |
| Backend implementations (UDP, AF_XDP, RDMA) | [`docs/internal/internals/backends.md`](docs/internal/internals/backends.md) | `include/backends/{udp,afxdp,rdma}/*`, `src/backends/` |
| The backends, step by step | [`docs/internal/internals/backends-walkthrough.md`](docs/internal/internals/backends-walkthrough.md) | `src/backends/{udp,afxdp,rdma}/*.cpp` |
| The loop, step by step | [`docs/internal/internals/loop-walkthrough.md`](docs/internal/internals/loop-walkthrough.md) | `src/runtime/loop.cpp`, `src/runtime/async/timer_handle.cpp` |
| The register engine, step by step | [`docs/internal/internals/engine-walkthrough.md`](docs/internal/internals/engine-walkthrough.md) | `src/runtime/registers/engine.cpp` |
| The path of a message | [`docs/internal/internals/message-path.md`](docs/internal/internals/message-path.md) | `include/backends/backend.h`, `src/backends/*/backend.cpp`, `include/net/frame_filter.h`, `src/runtime/loop.cpp`, `include/runtime/actions/routine_table.h`, `include/xdp/programs/` |
| Adding a backend | [`docs/internal/internals/adding-a-backend.md`](docs/internal/internals/adding-a-backend.md) | `include/backends/{backend,registry,multicast,remote_memory,one_sided,offload}.h`, `src/backends/registry.cpp`, `include/system/record.h`, `examples/backends/io_uring/`, `tests/support/conformance.h`, `tests/install/`, `cloudlab/tools/matrix.py` |
| XDP internals | [`docs/internal/internals/xdp.md`](docs/internal/internals/xdp.md) | `include/xdp/`, `src/xdp/` |
| XDP code generation | [`docs/internal/internals/xdp-codegen.md`](docs/internal/internals/xdp-codegen.md) | `include/xdp/gen/*`, `include/xdp/{operations,compiler,attach_mode}.h` |
| Cluster, `LocalSystem`, `RemoteSystem`, the bootstrap round | [`docs/internal/internals/cluster.md`](docs/internal/internals/cluster.md) | `include/system/*.h`, `include/discovery/*` |
| NIC features, kernel introspection | [`docs/internal/internals/nic.md`](docs/internal/internals/nic.md) | `include/system/nic/*.h`, `include/system/kernel.h`, `include/xdp/attach_mode.h` |
| Wire format, `BinarySerializable` | [`docs/internal/internals/serialization.md`](docs/internal/internals/serialization.md) | `include/utils/serializable.h` |
| CPU and isolation (`Placement`, `CGroup`, `IsolationLevel`, `async::this_thread`) | [`docs/internal/internals/isolation.md`](docs/internal/internals/isolation.md) | `include/system/cpu/*`, `include/runtime/async/thread.h`, `include/utils/intervals.h`, `include/commpass/options.h` |
| Logging | [`docs/internal/internals/logging.md`](docs/internal/internals/logging.md) | `include/utils/logger.h`, `src/utils/logger.cpp` |
| Concurrency and lifetime model | [`docs/internal/internals/concurrency.md`](docs/internal/internals/concurrency.md) | `src/commpass.cpp`, `include/runtime/loop.h`, `src/runtime/loop.cpp`, `include/runtime/async/*`, `include/system/*` |
| Exception map (generated) | [`docs/internal/internals/exceptions.md`](docs/internal/internals/exceptions.md) | `include/utils/error.h`, every `throw` in `include/` and `src/`, `analysis/exceptions/conditions.md`; written by `analysis/exceptions/census.py --generate` |
| Backend × action support | [`docs/internal/reference/support-matrix.md`](docs/internal/reference/support-matrix.md) | `include/backends/`, `include/commpass.h` |
| Tests | [`docs/internal/reference/tests.md`](docs/internal/reference/tests.md) | `tests/CMakeLists.txt`, `examples/protocols/CMakeLists.txt`, `tests/unit/`, `tests/privileged/`, `examples/protocols/tests/`, `examples/clean/tests/`, `tests/support/` |
| The test VM | [`docs/internal/getting-started/test-vm.md`](docs/internal/getting-started/test-vm.md) | `vm/Vagrantfile`, `ansible/commpass/prepare.yaml` (`vm: true`), the `vm-*` recipes of `justfile` |
| CloudLab tooling | [`cloudlab/README.md`](cloudlab/README.md) | `cloudlab/tools/*`, `cloudlab/presets/`, `cloudlab/profile.py` |
| The presets (page generated by `just presets`, pinned by a test) | [`docs/internal/getting-started/presets.md`](docs/internal/getting-started/presets.md) | `cloudlab/presets/`, `cloudlab/presets/campaigns/`, `cloudlab/tools/cli.py` (`presets`) |
| Ansible plays, the tuning role, the `just` recipes | [`ansible/README.md`](ansible/README.md) | `ansible/commpass/*.yaml`, `ansible/roles/`, `ansible/electrode/*.yaml`, `justfile` |
| The include-layer check | [`analysis/layering/README.md`](analysis/layering/README.md) | `analysis/layering/check_includes.py` |
| The docs-path check and the page coverage tests | [`analysis/docs/README.md`](analysis/docs/README.md) | `analysis/docs/check_paths.py`, `analysis/docs/test_agents_map.py`, `analysis/readability/test_api_coverage.py`, `analysis/docs/test_coverage.py` |
| The milestone scripts | [`analysis/milestone/README.md`](analysis/milestone/README.md) | `analysis/milestone/*.sh`, `analysis/milestone/ab_table.py`, the `milestone` recipe of `justfile` |
| The readability checks (comments, paragraphs, prose, bit operations, abbreviations) and the lint | [`analysis/readability/README.md`](analysis/readability/README.md) | `analysis/readability/check_*.py`, `analysis/readability/enabled.py`, `analysis/readability/hygiene_scope.py`, `analysis/readability/tidy.py`, [`.clang-tidy`](.clang-tidy), the tests' three `.clang-tidy`, the `clang-tidy` hook of `.pre-commit-config.yaml`, the `tidy` recipe of `justfile` |
| The throw census | [`analysis/exceptions/README.md`](analysis/exceptions/README.md) | `analysis/exceptions/census.py` |
| What runs on a change (`just check`, the hooks, the workflow) | [`docs/internal/getting-started/build-and-test.md`](docs/internal/getting-started/build-and-test.md) (§Lint and format) | `justfile`, `.pre-commit-config.yaml`, `.github/workflows/check.yml` |
| Glossary | [`docs/internal/reference/glossary.md`](docs/internal/reference/glossary.md) | none |
| Record lines the benchmarks print | [`docs/internal/reference/records.md`](docs/internal/reference/records.md) | `examples/*.cpp`, `examples/protocols/*.h` and `examples/clean/` (every `PREFIX key=value` print), `tools/kill_after_ready.py`, `cloudlab/tools/records/` |
| Result files (the schema, `results summarize`) | [`docs/internal/reference/results.md`](docs/internal/reference/results.md) | `cloudlab/tools/results.py`, `cloudlab/results/schema.json` (regenerate with `results schema` when the model changes; a test pins it), the `results` subcommand of `cloudlab/tools/cli.py`, `ansible/roles/commpass_run/` |
| Algorithms (`algos/`) | [`docs/internal/reference/algorithms.md`](docs/internal/reference/algorithms.md) | `algos/` |
| Lines-of-code count behind the paper | [`analysis/loc/README.md`](analysis/loc/README.md) | `analysis/loc/count_loc.py`, `analysis/loc/programs/` (frozen at the tag `paper-2026-09`) |
| External reading list | [`docs/internal/reference/resources.md`](docs/internal/reference/resources.md) | none |
| Repo quick start | [`README.md`](README.md) | none |
| The distributed systems 26/27 group project | [`DS_PROJECT.md`](DS_PROJECT.md) | `cloudlab/presets/group*.json`, the recipes of `justfile` it names |
| The Active Disk Paxos register and its campaign (group L) | [`analysis/adp/README.md`](analysis/adp/README.md) | `examples/protocols/active_disk_paxos_core.h`, `examples/adp_ycsb.cpp`, `ansible/commpass/adp_ycsb.yaml`, `analysis/adp/*.py` |
| The Disk Paxos register, the group project's bonus (group L) | [`analysis/dp/README.md`](analysis/dp/README.md) | `examples/protocols/disk_paxos_core.h`, `examples/dp_ycsb.cpp`, `analysis/dp/*` |
| Agent operating instructions | [`AGENTS.md`](AGENTS.md) (this file) | none |

## Install dependencies

Build and run time, by their Debian and Ubuntu names (adjust for your distribution):

- `g++-13`, `cmake` (3.24 or later), `ninja-build` and `pkg-config`: the toolchain. CMake finds
  libbpf, libxdp, libibverbs and libcgroup through pkg-config.
- `libfmt-dev`, `libbpf-dev`, `libxdp-dev`, `libibverbs-dev` and `libcgroup-dev`: the libraries the
  archive links. `libcgroup-dev` serves CPU isolation.
- `liburing-dev`, optional: the io_uring example backend under `examples/backends/` is built when
  it is found.
- `clang`, required at build time: its BPF target compiles the shipped BPF programs under
  `src/xdp/*.c` (the XDP support probe, the dispatcher, the AF_XDP redirect).
- `gcc-multilib` on Debian and Ubuntu, where a kernel-side routine is compiled: the generated program
  includes `<string.h>`, and under clang's BPF target that header needs the 32-bit stubs.
- `clang` at run time, optional: it compiles the body of a kernel-side routine whose program the
  store lacks. A node without it runs every backend and every user-space routine. It refuses such
  a kernel-side routine with the code `compiler-missing`.

Google Test is fetched by CMake through `FetchContent`. Do not install it system-wide.

`mold` is optional and recommended. CMake detects it at configure time and links with
`-fuse-ld=mold`, except under the `tsan` preset. Without it the build uses the system linker.

The lint and format tools are recommended:

- `pre-commit` fetches clang-format, clang-tidy, cmake-format, ruff and shellcheck itself, each at the
  version `.pre-commit-config.yaml` pins. The pinned version decides: the system's may differ.
- `clang-format`, `clang-tidy` and `clangd` on `PATH` serve the editors and a run on one file.
- The comment check needs the system `python3` with the clang binding (`clang.cindex`). The binding
  ships with `clang` on Arch and as `python3-clang` on Debian and Ubuntu. Its tests need
  `python3-pytest`.
- `just check` also needs `just`, `uv` and the docs requirements. `just setup` syncs the Python
  environment of the CloudLab tooling.

The compiler is pinned to `g++-13` in [`toolchain.cmake`](toolchain.cmake). Do not change the pin
without confirming with a human first: the code needs C++23 features of that compiler.

## Build

CMake presets ([`CMakePresets.json`](CMakePresets.json)) are the source of truth. Every configure,
build and test preset uses [`toolchain.cmake`](toolchain.cmake) and the directory
`build/<preset>/`.

```sh
cmake --preset debug          # configure (build/debug/)
cmake --build --preset debug  # compile (parallel)
cmake --install build/debug --prefix <dir>   # lib/libcommpassd.a (libcommpass.a from a Release build),
                                             # include/commpass/**, lib/cmake/commpass/: a consumer does
                                             # find_package(commpass CONFIG) and links commpass::commpass

# Other presets: release, profile (release with -g and frame pointers, for perf on
# the tiers), asan (ASan + UBSan), tsan (ThreadSanitizer), ubsan (UBSan only).
# ASan and TSan cannot be combined in one build.

# Convenience wrappers (configure + build):
./build_debug.sh
./build_release.sh
```

The toolchain forces `-Wall -Wextra -Wpedantic -Werror`, so the code must compile without a
warning. A sanitizer preset adds its `-fsanitize=...` flags to the compile and the link steps.

## Test

```sh
cmake --build --preset debug
ctest --preset debug          # prints the output of a failing test; the privileged tests skip without root
ctest --preset debug -L unit  # one label: unit | privileged | protocols
# or directly:
./build/debug/tests/commpass_test
```

Three Google Test binaries are registered through `gtest_discover_tests`, each with a label:

- `tests/unit/` builds `commpass_test` (label `unit`), which needs no root and no NIC. It holds
  every test over the loopback, UDP included: `init` runs no XDP probe for a single node or a
  UDP-only program.
- `tests/privileged/` builds `commpass_privileged_test` (label `privileged`). Its tests attach XDP
  or need the test NIC (`COMMPASS_TEST_IFACE`), an RDMA device, a veth pair, a netfilter rule or a
  cgroup. `just vm-test` runs them as root on VM node1.
- `examples/protocols/tests/` and `examples/clean/tests/` build `commpass_protocols_test` (label
  `protocols`): the protocol cores and the clean programs.

Shared test headers live in `tests/support/`. Add a test in the directory that matches what it
needs. CMake globs each directory, so re-run the configure step after you add a file. When you add
or change a public-API behavior, add a gtest. Run the `asan` and `tsan` presets occasionally: they
catch undefined behavior and data races that the default build does not see.
[`docs/internal/reference/tests.md`](docs/internal/reference/tests.md) lists every test file.

## Lint / type-check

The `-Werror` toolchain catches compile-time problems. Everything else runs through pre-commit:

```sh
pre-commit install --install-hooks                 # the commit hooks and the push hook (default_install_hook_types)

pre-commit run --all-files                         # whitespace, the formatters, ruff, shellcheck, the checks
just tidy                                          # the push hook over every unit: the lint
just check-ubuntu                                  # every line of just check, in a container of the workflow's Ubuntu 24.04
just push                                          # just check, then git push

just check      # what runs on a change: the debug, asan and release builds, the tests under debug
                # and asan (the privileged ones skip without root), mkdocs --strict, the hooks, the
                # preset validation, the type check and the tests of the tooling, then the checks of
                # the repository (the throw census, the exception map, the include layers, the docs
                # paths, the comments, the paragraphs, the bit operations, the abbreviations, and the
                # prose of the comments, the pages, the config files and the presets' prose fields)
                # and the lint over every unit of the tree (`just tidy`)
just vm-check   # every test as root on VM node1 (debug and asan), plus the VM cells a change
                # names: just vm-check "ukharon ring FD|pingpong"
```

`just check` is also the GitHub workflow (`.github/workflows/check.yml`), which runs on every pull
request. It is not a push hook: git connects to the remote before it runs one, and the
remote closes a connection that waits for the check's minutes. `just push` runs the check, then
pushes. The push stage's one hook is the lint of the pushed sources. The runner's tools are older
than a developer's: the clang binding of clang 18, g++ 13.3. `just check-ubuntu` runs the check in
a container of that environment (`tools/ci/`, docker) before a pull request does.
[`docs/internal/getting-started/build-and-test.md`](docs/internal/getting-started/build-and-test.md)
lists its steps and the hooks.

Configurations:

- [`.clang-format`](.clang-format): the LLVM style, 2-space indent, a column limit of 120, right
  pointer alignment. Every body sits on its own lines, except a one-line accessor inside its class
  and a one-line lambda passed as an argument. A blank line separates definitions, trailing
  comments are spaced and re-flowed, and string literals are kept whole. The includes of a file
  are three sorted blocks, a blank line apart: its own header, the project's headers, then the
  system's and the libraries'. The two commits that formatted the whole tree are in
  [`.git-blame-ignore-revs`](.git-blame-ignore-revs), and
  `git config blame.ignoreRevsFile .git-blame-ignore-revs` makes `git blame` skip them. The hook
  leaves three sets of files as they are. The copies of the paper's programs under
  `analysis/loc/programs/` are text frozen at the tag `paper-2026-09`, not code under maintenance.
  The fixtures under `analysis/readability/fixtures/` and the golden files under
  `tests/unit/xdp/golden/` are inputs that tests read as written. The file holds only what differs
  from the LLVM style.
- [`.clang-tidy`](.clang-tidy): one configuration for the library, the examples and the tests.
  The `bugprone-*`, `cert-*`, `clang-analyzer-*`, `concurrency-*`, `cppcoreguidelines-*`, `misc-*`,
  `modernize-*`, `performance-*`, `portability-*` and `readability-*` checks, without the ones the
  file turns off with a reason. Every check that is on is an error. The tests relax three in
  `tests/.clang-tidy` and its two copies under `examples/`. The lint reads
  `build/debug/compile_commands.json`, so configure the `debug` preset before running it.
  `just tidy` lints every unit in parallel with the clang-tidy the hook pins. A finding is fixed,
  or its line carries a `NOLINT` with the check's name and the reason.
- [`.cmake-format.yaml`](.cmake-format.yaml): 2-space indent, 100 columns, applied to every
  `CMakeLists.txt`.
- [`ruff.toml`](ruff.toml): the Python of the tooling (`analysis/`, `cloudlab/`, `tools/`). The
  hooks run `ruff format` and `ruff check`: 120 columns like the C++, Python 3.12, and the rule
  families the file selects (the style, the idiom, the likely bugs). E501 is off: the formatter
  wraps code and leaves long comments and strings as they are. A `subprocess.run` says whether a
  failure raises (`check=`).
- `shellcheck` runs through its hook over the shell scripts under `analysis/`, `tools/` and the
  build scripts of the root. The hook brings its own binary.
- [`.editorconfig`](.editorconfig): LF, 2-space indent and trailing-whitespace trimming, for
  editors that do not read `.clang-format`.

Run `clang-format -i` on a file you change if you do not have pre-commit installed. The editors
(clangd, VSCode, CLion) read the same [`.clang-format`](.clang-format).

## Docs

The MkDocs site is in `docs/internal/`. It is built with the
[Material](https://squidfunk.github.io/mkdocs-material/) theme and configured in
[`mkdocs.yml`](mkdocs.yml). From the repo root:

```sh
pip install -r docs/internal/requirements.txt
mkdocs serve              # http://127.0.0.1:8000/
mkdocs build --strict     # fails on a broken link, a broken anchor or a nav entry without its file
```

When you add a page under `docs/internal/`, add it to the `nav` block in `mkdocs.yml`. MkDocs
reports a page outside `nav` at the info level, so `mkdocs build --strict` does not fail on it.
Use the configured Material extensions (`admonition`, `pymdownx.tabbed`, `pymdownx.details`,
`pymdownx.superfences`) for callouts and tabs. Do not invent other visual conventions.

`just doxygen` renders the doc blocks of the public headers as an API reference under
`build/doxygen/html` ([`Doxyfile`](Doxyfile)). It needs `doxygen` and is not part of `just check`.
An example inside a doc block is a `\par Example` paragraph: `\example` names a file in doxygen.

## Code style

- C++23. Prefer the standard library, `<algorithm>` and ranges to hand-rolled loops where
  readability does not suffer.
- RAII throughout: no owning raw pointer outside the type that owns it. `new` and `delete` appear
  only inside such a type. There are four such places:
    - the allocation of `OwnedBuffer`;
    - the shared pointer of the dispatcher, with its detaching deleter;
    - the nodes of the lock-free stack of posted tasks in the loop;
    - the placement-new of `Commpass::create_state`.
- Smart pointers for ownership, references for non-owning access.
- Public headers carry doxygen `/** ... */` blocks in the style of
  [`include/commpass.h`](include/commpass.h). A public method you add needs one.
- 2-space indent, 120 columns, `PointerAlignment: Right`, no trailing whitespace, LF line endings.
  The formatter settles the rest.

## What NOT to edit manually

- `algos/**`: research artefacts (pseudocode and PDFs). Read-only.
- `vm/Vagrantfile` and the `vm` path of `ansible/commpass/prepare.yaml`: the provisioning of the
  test environment. One play provisions the VM and CloudLab, and its `vm` path adds Soft-RoCE.
  Change them only as a planned tooling change, never as a side effect of a code change.
- `toolchain.cmake`: the compiler pin is intentional.
- `external/` and `build/`: not source. `build/` is generated, `external/` holds external
  resources, and git ignores both.

## Documentation freshness

Treat documentation as part of the code:

- Update docs in the same PR or commit as the related code change.
- If the implementation and the docs disagree, the implementation and the tests in `tests/` win:
  update the docs to match.
- Do not document unverified behavior. If you cannot verify a claim against the code, drop it or
  mark it explicitly as uncertain.
- Specific watch-points:
    - When the signatures of [`include/commpass.h`](include/commpass.h) change, update
      [`docs/internal/api.md`](docs/internal/api.md) and the relevant page under
      [`docs/internal/programming-model/`](docs/internal/programming-model/).
    - When you add a public member to `Commpass` or a field to `include/commpass/options.h`, name
      it in a code span or a code block of [`docs/internal/api.md`](docs/internal/api.md)
      (`analysis/readability/test_api_coverage.py` pins it).
    - When the backends or `backends::Kind` change, update
      [`docs/internal/programming-model/backends.md`](docs/internal/programming-model/backends.md),
      [`docs/internal/reference/support-matrix.md`](docs/internal/reference/support-matrix.md) and
      [`docs/internal/internals/adding-a-backend.md`](docs/internal/internals/adding-a-backend.md).
    - When `include/runtime/async/*.h` changes (`thread.h` included), update
      [`docs/internal/programming-model/timers.md`](docs/internal/programming-model/timers.md).
    - When `include/runtime/registers/*`, `src/runtime/registers/*`,
      `examples/protocols/abd*_core.h` or `Commpass::create_register` change, update
      [`docs/internal/programming-model/registers.md`](docs/internal/programming-model/registers.md)
      and the `create_register` block in [`docs/internal/api.md`](docs/internal/api.md).
    - When `include/meta/state.h`, `include/mem/state_memory.h`, `include/xdp/state_map.h` or
      `include/meta/*.h` change, update
      [`docs/internal/programming-model/state.md`](docs/internal/programming-model/state.md),
      [`docs/internal/programming-model/dsl.md`](docs/internal/programming-model/dsl.md) or both.
    - When `include/system/cpu/*`, `include/commpass/options.h`, `include/utils/intervals.h`,
      `include/runtime/async/thread.h` or `Commpass::run` (in `src/commpass.cpp`) change, update
      [`docs/internal/internals/isolation.md`](docs/internal/internals/isolation.md) and the
      `Options` block in [`docs/internal/api.md`](docs/internal/api.md).
    - When `include/utils/logger.h` or `src/utils/logger.cpp` change, update
      [`docs/internal/internals/logging.md`](docs/internal/internals/logging.md).
    - When you add or remove an example or change its command line, update
      [`docs/internal/examples.md`](docs/internal/examples.md), which names every program
      (`analysis/docs/test_coverage.py` pins it).
    - When the command line or the output of `abd_classic` or of `pingpong --pair` changes, update
      [`docs/internal/getting-started/two-processes.md`](docs/internal/getting-started/two-processes.md),
      which pastes both.
    - When the message of a throw changes, check
      [`docs/internal/getting-started/troubleshooting.md`](docs/internal/getting-started/troubleshooting.md):
      it quotes the messages a first run meets.
    - When a program prints a record line under a prefix of its own, add the prefix to
      [`docs/internal/reference/records.md`](docs/internal/reference/records.md) (the same test
      file pins it).
    - When you add a recipe to the `justfile`, name it as `just <recipe>` on
      [`ansible/README.md`](ansible/README.md), and a `vm-*` recipe on
      [`docs/internal/getting-started/test-vm.md`](docs/internal/getting-started/test-vm.md) too.
    - When `include/net/{frame,packet,socket}.h`, `include/net/header/*` or
      `include/net/address/*` change, update
      [`docs/internal/internals/net.md`](docs/internal/internals/net.md).
    - When a backend under `include/backends/{udp,afxdp,rdma}/` changes, update
      [`docs/internal/internals/backends.md`](docs/internal/internals/backends.md).
    - When `include/xdp/gen/*`, `include/xdp/compiler.h`, `include/xdp/operations.h` or
      `include/xdp/attach_mode.h` change, update
      [`docs/internal/internals/xdp-codegen.md`](docs/internal/internals/xdp-codegen.md).
    - When `include/system/nic/*` or `include/system/kernel.h` change, update
      [`docs/internal/internals/nic.md`](docs/internal/internals/nic.md).
    - When `include/utils/serializable.h` or the shape of a `serialize` or `deserialize` changes,
      update
      [`docs/internal/internals/serialization.md`](docs/internal/internals/serialization.md).
    - When you add a `throw` in the library, give it a code from
      [`include/utils/error.h`](include/utils/error.h), then run
      `python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md`;
      the `exception-map` hook refuses an untyped throw or a stale page.
    - When a condition is counted and not thrown, list its counter in
      `analysis/exceptions/conditions.md`.
    - When `src/commpass.cpp::run`, `runtime::Loop` (`include/runtime/loop.h`,
      `src/runtime/loop.cpp`), `async::TimerHandle` or a thread-spawn site changes, update
      [`docs/internal/internals/concurrency.md`](docs/internal/internals/concurrency.md).
    - When `algos/` gains or loses an algorithm, update
      [`docs/internal/reference/algorithms.md`](docs/internal/reference/algorithms.md).
    - When `vm/Vagrantfile` or the `vm` path of `ansible/commpass/prepare.yaml` changes, update
      [`docs/internal/getting-started/test-vm.md`](docs/internal/getting-started/test-vm.md).
    - When [`CMakePresets.json`](CMakePresets.json), [`build_debug.sh`](build_debug.sh) or
      [`build_release.sh`](build_release.sh) change, update
      [`docs/internal/getting-started/build-and-test.md`](docs/internal/getting-started/build-and-test.md)
      and the `Build` section above.
    - Every file of an entry of `analysis/readability/enabled.py` keeps its head comment and its
      doc blocks: the `comment-check` hook refuses a file without them.
    - The entries are the whole of `include/` and `src/`, `examples/*.cpp`,
      `examples/protocols/*.h`, the clean programs and the example backends; every name in them
      follows the conventions of the lint
      ([`analysis/readability/README.md`](analysis/readability/README.md)).
    - When you add a directory to `include/` or `src/`, add it to `ENABLED` in
      `analysis/readability/enabled.py`.
    - The tests (`tests/`, `examples/protocols/tests/`, `examples/clean/tests/`) are under the name
      checks of the lint and the paragraph, prose, bit-operation and abbreviation checks; the comment
      check does not read them.
    - A function body keeps no more than 25 lines in a row without a blank line: put one between
      the steps (`analysis/readability/check_paragraphs.py`, the `paragraph-check` hook).
    - When [`.clang-tidy`](.clang-tidy), [`.pre-commit-config.yaml`](.pre-commit-config.yaml) or
      [`.cmake-format.yaml`](.cmake-format.yaml) change, update the `Lint / type-check` section
      above and the `Lint and format` section in
      [`docs/internal/getting-started/build-and-test.md`](docs/internal/getting-started/build-and-test.md).
    - When a file the prose names moves, run `python3 analysis/docs/check_paths.py` (the
      `docs-paths` hook runs it too) and fix every page it lists in the same commit.
    - When the cells of `cloudlab/tools/matrix.py`, `ansible/commpass/*.yaml` or `ansible/roles/*`
      change, update the "Scenario matrix" section of `cloudlab/README.md` and the table in
      `ansible/README.md` in the same commit.

## PR / commit expectations

- Single-purpose commits. The subject is a scope, a colon and a description, as in `git log`:
  `tests: pin the bootstrap-timeout plumb into the cluster.`
- The scope names the directory or the area the commit changes (`runtime`, `docs`,
  `analysis/loc`). A commit over several areas separates them with commas (`ansible, cloudlab`).
- Include the docs change in the same commit as the code change it describes.
- Before opening a PR, run `ctest --preset debug` if you touched code and `mkdocs build --strict`
  if you touched docs. `just check` runs everything a change must pass, the lint included, and
  `just push` runs it and then pushes.
