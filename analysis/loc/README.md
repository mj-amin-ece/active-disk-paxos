# Lines of code behind the paper (RQ3)

`count_loc.py` counts, with [cloc](https://github.com/AlDanial/cloc) (code
lines: no blanks, no comments), the source behind every line of the paper's
implementation-effort table: each compared system against its commpass
re-implementation. `loc.txt` is its output, committed so that every number in
the paper can be traced to a file. The record lists, per system, every counted
file (or named part of a file) with its lines, its bucket and a note. It also
names the commit of every repository it was produced from.

The numbers the paper quotes are the protocol column. They are counted from
the frozen copies, so they are the same at every recount. The framework table
(the commpass library by category and backend) is the tree's at the commit the
header of `loc.txt` names, so it moves with the library.

## Prerequisites

- `cloc` on `PATH`.
- The compared systems checked out side by side, by default under
  `~/projects/usi` (override with `LOC_ORIGINALS=/path`):
  `Electrode`, `det-bypass` (the FiDe authors' repository, which also holds
  the uFD probe), `ukharon`, `swarm-kv`. The commits the record was produced
  from are written at the top of `loc.txt`.
- On the commpass side the counted programs are the pruned copies in
  [`programs/`](programs/README.md), frozen at the tag `paper-2026-09` and not
  built in the current tree. At the tag they lived in a `clean/` subdirectory
  of the examples; the README there says how to build them from the tag. The
  same programs rewritten on the current API are under `examples/clean/`. Those
  are built and tested, not counted: a new count would be a new claim.

## Run

```sh
python3 analysis/loc/count_loc.py > analysis/loc/loc.txt
```

## Buckets

Every file goes into exactly one bucket, the same six on both sides:

| bucket | what | quoted in the paper |
|---|---|---|
| `protocol` | the protocol's own source | yes |
| `offload` | Electrode's eBPF handler, its kernel-side normal case | yes, with the protocol |
| `library` | transport and support code above the platform libraries that the binary needs: what commpass absorbs on our side | the second column of the record |
| `harness` | benchmark scaffolding: argument parsing, result files, statistics, drivers | no |
| `apart` | what the original implements and the measured configuration never runs (view change, the rest of a membership service) | no |
| `unused` | code the binary links or ships that the measured path never reaches (a key index, a hash library) | no |

The record also holds the paper's other table, what commpass itself is made
of. Every `.h`/`.cpp` under `include/` and `src/` is in exactly one cell
(action category by backend), and a manifest lists the files behind each cell.
The categories are generic, communication, time, routines and registers; the
backends are shared, UDP, AF_XDP and RDMA. The two RDMA backend files that
serve both planes are split by method. The kernel-side actions with their code
generation, which the paper does not present, are listed apart.

The record's first table gives each pair twice: `protocol` (plus `offload`) as
the paper quotes it, and with `library` added. The two readings of the
comparison, "the protocol alone" and "everything the developer had to have
above the platform", so stand side by side. For the two probes the datapath
code lives inside the program. Their `protocol` bucket is the main file alone
and the `library` bucket the helpers it calls, so only the sum is the figure
of the whole program. The docstring of `count_loc.py` states what is taken
from each system and how Electrode's replica is counted as compiled for the
measured build.
