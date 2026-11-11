# The paper's figures from the tree

The commpass series of the paper's three figures, re-run from this tree at
the paper's own points and put beside the series of the paper. The competitors
(Electrode, uKharon, FiDe, DM-ABD) are not re-run: their series on the page
are the paper's. One module holds the campaign's points. Three scripts run
them through the plays. The module reads the result files of the
`commpass_run` role back and prints the comparison as a Markdown table.

| file | what it does |
|---|---|
| `figures.py` | The single source of the grids, and the comparison. `points <figure>` prints the campaign's runs, one line per play run: the result file's slug, the play, its variables as JSON, the x and the wave. `page <figure> <results-dir> <paper-data> [--state stock\|tuned]` prints the comparison table of the results under `<results-dir>` with the paper's series. Every campaign point is present on both sides or refused by name. The detectors' metric is the paper's: the monitors' false positives over the minutes of the run and the total links. `sweep-table <tag-dir> <tree-dir>` prints the node sweep on the tree beside the tag, whose result files are the record of its own play. `compare-close <figure> <results-dir> <page> [--state stock\|tuned] [--only series:x,series:x] [--against close\|paper]` compares the results with the previous close, read from the tree column of its page under the same bound. `--only` names the points of a second pass or of the tag's run. `--against paper` takes the page's paper column as the reference: the tag on the hosts of the time, for a run of the tag on the hosts of today. `beside <figure> <page> --only series:x,… label=dir …` prints one table at the named points, with the page's paper and tree columns and one column per run directory. The runs are the tag, the before tree or an earlier close on the hosts of today, beside the tree. `complete <result-file>` exits 0 when the file carries its play's record (the runners' done check). `tag-check <play> <vars-json>` refuses, by name, a point variable the tag's play does not declare. |
| `common.sh` | Sourced by the scripts: the tier's inventory, the `ansible-playbook` wrapper and `run_point`. `run_point` is one play run with its `results_file`, skipped when the file is already there with its play's record (`figures.py complete`). A run killed under a deploy leaves a file without one, and the next campaign runs that point again. A rerun continues where it stopped. Every transcript is under `<outdir>/logs/`. |
| `vr.sh [--only <slug,slug>] [--tree tree\|tag\|before\|/local/<dir>] <tier> <outdir>` | The VR load sweep: udp, afxdp, rdma × f 1, 2, 3 × load 1 … 256 (81 points), one client node, `retransmit_ms` 10. A point sends 200 000 requests (1 000 000 on rdma). This is the paper's untuned, unpinned grid, so `just tune <tier> default` comes first. |
| `fd.sh [--only <slug,slug>] <tier> <outdir> <stock\|tuned>` | The detectors' threshold sweep: `ukharon_fp` on udp, afxdp, rdma and `fide_mcast_fp` on rdma at a 10 µs heartbeat. It covers thirteen thresholds (10 … 630957 µs, every fourth of the paper's fifty), 60 s each. The first wave's three sessions run at once on nodes 1-3, 4-6, 7-9 (`fp_node_offset`), the second wave alone. `tuned` passes `fd_isolation=high fd_kernel_cores=require fd_queues=0 fd_power=high`, after the caller's `just shield <tier> 2-19` and `just tune <tier> tuned` on all nine nodes. `stock` passes `fd_isolation=none`. |
| `registers.sh [--series <s,s>] [--tree tree\|tag\|before] [--ipoib] <tier> <outdir>` | The head-to-head, then the node sweep. The head-to-head is `abd_ycsb.yaml`: three servers, sixteen client processes on four hosts, one register, zipf, workloads A and B. On AF_XDP it runs four client processes, one per host. Its series are `rdma_onesided` and `rdma_classic` at the 2-byte word, `rdma_message` at 2 and 64 bytes, `udp_message` and `afxdp_message` at 64. The RDMA series run over IPoIB as the paper's, so `just rdma <tier>` comes first. Every client's latency dump is fetched to `<outdir>/<slug>.dumps/`. The node sweep is `dsm.yaml`: `{udp,afxdp,rdma}_message` and `rdma_onesided` at n 3, 5, 7, 9 with one writer and one reader, and the writers × readers grid at 9. Every point runs 20 000 ops. The active processes of both plays serve on after their result until `run_timeout` ends them. The points therefore carry a bound sized to the load (120 s and 90 s) instead of the plays' 600 s default. `--series rdma_onesided,rdma_message` runs the named series of the sweep alone, without the head-to-head. `--tree tag` runs the paper's tag deployed beside the tree through its own plays, every point variable checked against the tag's play (`figures.py tag-check`). `--tree before` runs the before tree (`/local/commpass-before`) through the tree's own plays. `--ipoib` runs the points over the IPoIB plane (`use_ipoib=true`), as the RDMA series of the head-to-head: `just rdma <tier>` first. That is the InfiniBand fabric by name, where the cluster LAN's own port is RoCE (the r320's ConnectX-3 VPI card). The tag's RDMA rows over the LAN are InfiniBand numbers, because its port discovery defaults to the first port on the PCI function. The tree's rows are the named interface's, RoCE. |
| `tag.sh <tier>` | The paper's tag beside the tree: its worktree at `/tmp/commpass-paper`, and a check that every node holds its tree built at `/local/commpass-paper`. |
| `test_figures.py` | The points, the readers of both sides, the comparison's bound by the metric's direction, the refusal of a missing point, the table. Also the done check of a result file, the recipe's state word and the scripts' options through a dry run. |

`just figures <tier> <vr|fd|registers> <workspace> [stock|tuned]` runs a
script into `<workspace>/<figure>`, and the detectors into
`<workspace>/fd-<state>`. The stock and the tuned sweeps therefore never share
a directory: the scripts are resumable by result file, and a shared directory
would read the second state's points as done. The recipe passes the state word
to `fd.sh` alone (`vr.sh` and `registers.sh` take the tier and the directory).

`--only slug,slug` on `vr.sh` and `fd.sh` runs the named points alone: the rows
over the bound get their second pass at their points. `vr.sh --tree tag` runs
the paper's tag deployed beside the tree (`/local/commpass-paper`, `tag.sh`),
as `registers.sh --tree tag` does. It runs the plays of the tag's worktree, or
of the ansible directory `TAG_ANSIBLE_DIR` names, with every point variable
checked against the tag's play (`figures.py tag-check`). `--tree before` on
both scripts runs the before tree of the milestones through the tree's own
plays. `vr.sh --tree /local/<dir>` runs any tree deployed beside it the same
way: an earlier close on the hosts of today shows the tree's own history at a
point. `FIGURES_DRY_RUN=1` makes `run_point` print the point in place of the
play (the scripts' tests).

The paper's data files are not in this repository. `page` takes their path as
its third argument:

- the VR grid: the `results.csv` of the paper's VR campaign;
- the detectors: the data directory of its detector campaign (four files,
  `results_{ukfp_,}{untuned,tuned}.csv`, read at `hb_us` 10);
- the registers: the data directory of its register campaign (its
  `samples_q.csv`, the quantile sample at `node=all`);
- the node sweep: the `results-final.csv` of its node sweep (its rows averaged
  over nodes and repetitions per role, as the tree's are over nodes).

The rule the page applies: a commpass series is not worse than the paper's by
more than 5 % at any point, or the testbed explains the difference with
evidence. More throughput is better, less latency and fewer false positives
are better. Two facts of the testbed are on record. The tiers run a later
kernel than the paper's 6.17. The UDP detector curve at a 10 µs heartbeat was found to
be the testbed's, the paper's own tag reading the same. A difference neither within the bound nor explained is a
defect of the close.
