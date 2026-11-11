# The paper's programs on the current API

These are the short programs behind the paper's lines-of-code table,
rewritten on the current API. A detector is one `.cpp` file. `c_abd` and
`c_vr` are a protocol header and a short driver each. The benchmark
scaffolding sits in two harness headers beside them: `fd_harness.h` serves
the four detectors and `vr_harness.h` serves `c_vr`. `fd_rules.h` holds the
two decision rules that `c_ufd_two_sided` and `c_fide_multicast` share with
their test. The programs are built with the examples as
`build/<preset>/examples/clean/c_*`. They are the entry point for a reader,
or a student project, who wants the paper's algorithms on this library. The
flags, cores and harnesses of the full examples are left out.

| Program | The paper's | What it shows |
|---|---|---|
| `c_abd.h` + `c_abd.cpp` | ABD-C (Figs. 7 and 8) | The multi-writer atomic register on `registers::Register` and `Batch`, with both planes behind one driver. It prints the `DSM-RESULT` line. |
| `c_vr.h` + `c_vr.cpp` | VR-C (Fig. 3) | The normal case of Viewstamped Replication on `receive`, the keyed `quorum` and `send`. The paper's program counted the votes by hand. The view change is in the full example. |
| `c_ufd_two_sided.cpp` | uFD-C two-sided | uKharon's ring detector on `cron` and `receive`. |
| `c_ufd_onesided_read.cpp` | uFD-C one-sided read (Fig. 4) | The same detector on the backend's remote memory: a local store and a one-sided READ. |
| `c_fide_onesided_write.cpp` | FiDe-C one-sided write (Fig. 5) | FiDe's all-to-all detector as one-sided WRITEs into every peer's memory. |
| `c_fide_multicast.cpp` | FiDe-C multicast (Fig. 5) | The same detector on one `multicast` per period and a per-peer timeout window. |

The paper's text is frozen under `analysis/loc/programs/` (the tag
`paper-2026-09`) and is what the paper's table counts. These files are not
counted again: a new count would be a new claim. Their tests are under
`tests/` here and run in the protocols test binary. They cover the ABD
program over three loopback instances, the normal case of the VR program
over four, and the detectors' two rules. `c_abd` takes the command line of
`abd` and `c_vr` the positional words of `vr`. Each prints its full example's
result line, `c_abd` without the `fabric` field. So the register play and
the VR play run them too (`binary=clean/c_abd`, `binary=clean/c_vr`).

Nothing here is a template for an assignment. The programs are the paper's,
on the current API and under the style rules of the tree: the names and the
braces the lint asks for. The frozen copies keep the paper's text.
