# The counted programs (frozen)

Pruned copies of the programs behind the paper's lines-of-code table, one
directory per figure line, with the benchmark scaffolding in two shared
headers (`fd_harness.h`, `vr_harness.h`) counted apart. They are the paper's
artefact: frozen at the tag `paper-2026-09`, where they lived under
`examples/clean/`, built as `build/<preset>/examples/c_*` and were counted
into `../loc.txt`. In the current tree they are not built (the library's API
moves on with the cleanup; the first rename would break them) and are not
re-counted (a new count would be a new claim; cleanup design spec R4).

| Directory | Program | Original it pruned (at the tag) |
|---|---|---|
| `vr/` | `c_vr` | `examples/vr_equal.cpp` + `vr_core.h` (harness: `vr_harness.h`) |
| `fide_multicast/` | `c_fide_multicast` | `examples/fide_mcast_fp.cpp` + `ukharon_core.h` (harness: `fd_harness.h`) |
| `fide_onesided_write/` | `c_fide_onesided_write` | `examples/fide_passive_fp.cpp` + `ukharon_core.h` |
| `ufd_onesided_read/` | `c_ufd_onesided_read` | `examples/ukharon_pull_fp.cpp` + `ukharon_core.h` |
| `ufd_two_sided/` | `c_ufd_two_sided` | `examples/ukharon_fp.cpp` + `ukharon_core.h` |
| `abd/` | `c_abd` (`c_abd.h` the protocol, `c_abd.cpp` the driver) | `examples/abd.cpp` + `abd_core.h` |

The same programs rewritten on the current API — built, tested and run by
the matrix — are under `examples/clean/` (offload readiness, phase 5); they
are not counted either. In the current tree the originals are `examples/vr.cpp` with
`--log --execute-replicas --commit-broadcast`, `examples/fd.cpp` with the
flag sets listed in `docs/internal/examples.md` (the former `fide_mcast_fp`,
`fide_passive_fp`, `ukharon_pull_fp`, `ukharon_fp`), and `examples/abd.cpp`
with `examples/protocols/abd_core.h`.

To build the copies, check the tag out beside the tree:

```sh
git worktree add /tmp/paper paper-2026-09
cmake --preset debug -S /tmp/paper -B /tmp/paper/build/debug
cmake --build /tmp/paper/build/debug --target c_vr c_abd c_fide_multicast c_fide_onesided_write c_ufd_onesided_read c_ufd_two_sided
```
