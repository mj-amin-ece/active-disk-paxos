# analysis/layering

The include-layer check. Every `#include "..."` under `include/` and `src/` is
an edge from the including file's layer to the included path's layer. An angle
include of a project header is an edge too; a system header is not. The layer
is that of the first directory: `src/` mirrors `include/`, and the root headers
map as the table says.

| layer | directories |
|---|---|
| 1 | `utils/`, `mem/` |
| 2 | `net/` (addresses, headers, packets, messages, sockets) |
| 3 | `system/` (interfaces, cpu and cgroups, the kernel, the cluster) |
| 4 | `discovery/` (the bootstrap round) |
| 5 | `meta/` (the DSL: conditions, updates, the state, the kernel verdict) |
| 6 | `xdp/` (code generation, programs, the dispatcher, the attach probe) |
| 7 | `backends/` (`backend.h`, `registry.h`; `udp/`, `afxdp/`, `rdma/` private) |
| 8 | `runtime/` (the loop, the routines, the timers, the registers) |
| 9 | `commpass.h`, `commpass/options.h`, `src/commpass.cpp` (the facade) |

Three rules:

1. no edge points up;
2. layers 8 and 9 include of layer 7 only `backends/backend.h`,
   `backends/registry.h` and the one-sided capability `backends/one_sided.h`.
   The per-transport directories are private to layer 7;
3. `include/commpass.h` includes only what its signatures need: `meta/`,
   `runtime/actions/`, `runtime/async/`, `runtime/registers/register.h`,
   `commpass/options.h`, `xdp/quorum_handle.h` (the type `quorum_kernel`
   returns).

An edge on the allow-list (`ALLOWED` in the script) is reported, not failed.
The list is empty and the real-tree test pins it empty, so a new entry is a
deliberate decision, not a shortcut. A file the map does not place is an error:
a new top-level directory is a layering decision.

```
python3 analysis/layering/check_includes.py            # text, exit 1 on a violation, an unmapped file or a facade include
python3 analysis/layering/check_includes.py --format json
```

Tests: `uv --project cloudlab run pytest analysis/layering`.

The check prints one line per violation, allowed edge, unmapped file and facade
include, then a summary line: `0 violations, 0 allowed, 0 unmapped, 0 facade`
on the tree as it is. It runs in `just check` and as the pre-commit hook
`layering` on every commit that touches `include/` or `src/`;
`test_the_real_tree_has_no_edge_outside_the_allow_list` pins the state.
