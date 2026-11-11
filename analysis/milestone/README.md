# The milestone scripts

A milestone measures a change of the tree on the VM and on each hardware
tier. On the VM it runs the suites and the scenario matrix. On a tier it
runs the matrix, the sanitizer, the comparison with the previous milestone
and the A/B. The gate of the A/B: no milestone more than 5 % slower on any
backend of either tier. The VM half is `just vm-check` and `just vm-matrix`.
The hardware half is these scripts. They live in the tree so that every
milestone runs the same steps and the record names what ran.

| file | what it does |
|---|---|
| `milestone.sh <preset> <before-ref> <workspace-dir> [<old-label> <new-label>]` | The whole milestone of one tier: `tier.sh`, then six rounds of `fp.sh`. |
| `tier.sh` (the same arguments) | Clean the nodes, `just deploy` and `just build` this tree, `just matrix`, the unit tests under asan. Then `just compare <preset> <file-or-ref> --force`: the matrix copied before the run first, the one at `<before-ref>` when the tier has no page on disk. Then the before tree beside the new one, `AB_ROUNDS` rounds of `ab.sh` (five by default), the table. |
| `ab.sh <tier> <reps> <outfile>` | The A/B: the gated cells on both trees in alternating pairs, one line per run. The cells are the four ping-pongs, VR f=1 on UDP, AF_XDP and RDMA, and the registers (the message plane over UDP, the one-sided plane over RDMA). The detectors' kernel twins run too: ukharon's ring on the kernel-side receive over UDP and AF_XDP, the last node killed three seconds in. Their detection latency `detect_ms` is read from the run's result file. |
| `actions.sh [--dry-run] <tier> <outdir>` | The baseline: the primitives play at each power level on every backend and the register cells at three nodes. Each runs under `perf stat -e cycles,instructions,task-clock` on every program of the run (`run_wrapper`, the stat file fetched through `run_stat_out`). `actions_table.py <outdir>` renders the table of the page into `<outdir>/table.md`: p50, p99, cycles and instructions per operation over the whole run, the CPU share as task-clock over the wall. |
| `profile.sh [--dry-run] [--figure dsm\|vr] <tier> <point-slug> <tree\|tag> <outdir>` | One node-sweep point (`figures.py points dsm` names them) with `perf record` attached to the programs of the active nodes for eight seconds inside the load. `--figure vr` takes a VR point and profiles the primary and the first client node. The point runs on the tree's `profile` build (the release flags with the symbols and the frame pointers) or on the paper's tag deployed beside it. The operation count is raised to three million so every role is still loading when the record ends. Two `perf report` texts are fetched from each host: `<slug>.<tree>.<host>.perf.txt` (the self time with its callers) and `.perf-children.txt` (the inclusive time). The run role's `run_wrapper` is the other way to record: the whole program. |
| `fd_latency.py <result.json>` | The detection latency of one detector run: the first `FD-SUSPECT` of the victim after its `FD-DEATH-PLANNED`, in milliseconds (`detect_ms=…`). Exit 2 with the reason when the run has no planned death or no suspicion of the victim after it. |
| `fp.sh <tier> <reps> <outfile> [--old-log <path>]` | The probe cell (`ukharon_fp, isolation high [udp]`) on both trees, its `FD-FP-SUMMARY` line fetched from node1 and node2 after each run. |
| `tuned.sh <tier> <outfile>` | The paper's tuned detectors through the library: the probe cell on three shielded nodes. The configuration does the paper's hand-tuning: HIGH_PERFORMANCE, the boot-isolated cores required, queue 0, the high power level. It runs a 10 µs heartbeat over `X_US` (50 100 200 1000 by default) on the three backends, and fetches every node's `FD-FP-SUMMARY` per point. `BASE_DIR=/local/commpass-before` runs the milestone's before tree. The shield and the tune play are the caller's. |
| `figures/` | The commpass series of the paper's three figures, run from the tree at the paper's points. It holds `figures.py` (the points, the readers, the comparison), `vr.sh`, `fd.sh`, `registers.sh`, their README. |
| `ab_table.py <ab-file> [tier-label] [old-label] [new-label]` | The A/B file as a Markdown table: medians, runs (min..max, n), the delta of the medians, a gated delta past 5 % in bold, the failed runs. The detection latency is reported, not gated. |
| `actions_table.py <outdir>` | The table of the baseline from the result files and the stat outputs `actions.sh` left in `<outdir>`. |

`just milestone <preset> <before-ref> <workspace-dir> ["old label" "new label"]`
runs `milestone.sh`. The labels title the two tree columns of the table (by
default `before (<before-ref>)` and `after (<HEAD>)`).

`just figures <tier> <vr|fd|registers> <workspace-dir> [stock|tuned]` runs the
campaign for one of the paper's figures from `figures/` into `<workspace-dir>/<figure>`.
The detectors go into `<workspace-dir>/fd-<state>` (`figures/README.md`).

## What it needs

- `COMMPASS_CLOUDLAB_USER` set to the CloudLab user the tier is reached as
  (the rule of the inventory generator, `cloudlab/tools/inventory.py`).
- The inventory of the tier at `ansible/inventories/<preset>.yaml`, and the
  nodes prepared (`just prepare <preset>`).
- `<before-ref>` reachable in this repository. `tier.sh` checks it out in
  a worktree at `/tmp/commpass-before` (created, or moved to the ref when
  it exists). It deploys and builds it into `/local/commpass-before` on the
  nodes with the plays of that ref; this tree goes to `/local/commpass`.
  `tier.sh` refuses to go on when the worktree is not at the ref.
- The comparison runs with `--force` because the record of the milestone
  checks the node states, not the tool. The record is untracked (kept out of
  the published tree), so the matrix on disk is the one the previous
  milestone ended with. A before-ref from before the record left the tree
  carries the page of some earlier run. So `tier.sh` copies the matrix file
  of the tier into the workspace before its run (`before-matrix-<preset>.md`),
  and the comparison reads that copy first. It reads the matrix committed at
  the ref only when the tier has no page on disk (`just compare <preset> <file>`
  takes a file too).
- `AB_ROUNDS=10` sets the rounds of the A/B. The default is five, the count
  for the xl170; the r320 takes ten.
- A before tree older than the `commpass_run` role wrote the log of the
  probe to `/tmp/ukharon-fp.log`: `FP_OLD_LOG=/tmp/ukharon-fp.log`
  (or `fp.sh --old-log`) names it. Both trees on the role read
  `/tmp/commpass-run/fd-0.log`.

## What it leaves under the workspace directory

- `tier-<preset>.log`: the step lines with the exit code and the one-line
  summary of each step, the table at the end; the source of the record.
- `deploy-`, `build-`, `matrix-`, `asan-`, `compare-`, `before-<preset>.log`:
  the transcript of each step.
- `before-matrix-<preset>.md`: the matrix file of the tier as it was before
  the run, when the tier had one.
- `ab-<preset>.txt` (the A/B lines) and `ab-<preset>.run.log`. Under
  `ab-logs/<preset>/`, one transcript per run, `<cell>.<old|new>.<rep>.log`,
  and the result file of each detector run, `<cell>.<old|new>.<rep>.json`.
- `fp-<preset>.txt` (the probe lines), `fp-<preset>.run.log`,
  `fp-<preset>.<old|new>.<rep>.log`.

The matrix itself writes the matrix file of the tier
(`.matrix/baselines/<preset>.md`, or under the directory `COMMPASS_BASELINES`
names) and its logs under `.matrix/<preset>/`.

## Re-running a part

`ONLY="vr_f_1_udp pingpong_auto" ab.sh <tier> 5 <outfile>` restricts the
rounds to those cells. `OLD_DIR=/local/commpass-phase1` points the old side
of the A/B at another deployed tree. `NEW_VARS='"vr_flags": "--unicast"'`
adds play variables to the runs of the new tree only, for a control the old
tree cannot run: here VR on the send loop against the old tree. The table
reads any such file.

## The test

The tests under `tests/` read the scripts and run the Python tools:

- `test_ab_table.py` folds an xl170 A/B file (`tests/fixtures/ab-xl170.txt`,
  one failed run) and checks the columns of the table, its medians and its
  failed-runs line.
- `test_ab_extract.py` runs the record extraction of `ab.sh` under GNU grep.
- `test_fd_latency.py`, `test_actions_sh.py`, `test_profile_sh.py`,
  `test_registers_sh.py` and `test_tier.py` pin the other scripts.

`uv --project cloudlab run pytest -q analysis/milestone` runs them.
