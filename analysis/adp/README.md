# The Active Disk Paxos campaign

The benchmarks of the distributed systems project of group L ([`DS_PROJECT.md`](../../DS_PROJECT.md)): the
latency-throughput curves of the Active Disk Paxos register on CloudLab's xl170 and r320. The protocol is
[`examples/protocols/active_disk_paxos_core.h`](../../examples/protocols/active_disk_paxos_core.h), the program
[`examples/adp_ycsb.cpp`](../../examples/adp_ycsb.cpp) and the play
[`ansible/commpass/adp_ycsb.yaml`](../../ansible/commpass/adp_ycsb.yaml) (`just adp-ycsb`).

| File | What it does |
|---|---|
| `campaign.py` | the grid of the project, its runs on a preset, the CSV of the result files and the figures |
| `local.py` | the same grid on one Linux host, over UDP on the loopback: a check of the pipeline, not a measurement of a datacenter |
| `compare_abd.sh` | on the loopback, the unloaded comparison with the CAS-ABD of the repository (`abd_ycsb`) |
| `contention.sh` | on the loopback, two clients on only 8 registers, with the ranked read and the fast read |
| `ablation.sh` | on the loopback, the register without its refresh rule, without its catch-up and without its landing prediction |
| `starvation.sh` | on the loopback, two configurations where a key stays busy, ten runs each: the slowest operation and the window |
| `mutate.py` | the mutation testing of the core: each mutation alone, every test in a process of its own |
| `sweep.py` | rewrites the randomized test into a sweep of many seeds, replica counts and client counts (in a scratch clone) |

## The grid

- The backends `udp`, `afxdp` and `rdma`. On the r320, `--ipoib` adds `rdma` over the native InfiniBand port.
- 1, 3 and 5 member nodes of the seven, so 6, 4 and 2 client nodes.
- The workloads `read` (only reads), `write` (only writes of random values) and `mixed` (50 % of each).
- One curve per backend and member count. Its load ladder is in order of offered load. It starts with one client
  node at 1, 2, 4, 8 and 16 operations in flight. Then come 2, 3, ... client nodes at 16, and every client node at 32
  and 64. The depth of the multi-client rungs is `--depth` (16 by default).
- 1024 registers drawn uniformly, a 16-byte value, 50 000 measured operations per client after 5 000 of warm-up and
  at least 3 s of load. A client keeps its load on after its window until the play reaps it.

`python3 analysis/adp/campaign.py points` prints the 270 runs of a preset (360 with `--ipoib`).

## On CloudLab

From the root of the fork, once the experiment is bootstrapped (`DS_PROJECT.md`, steps 1 to 6):

```sh
just iterate groupl-xl170                     # deploy the tree and build the release preset on every node
just adp-ycsb groupl-xl170 udp 50 3 1 1       # one point by hand: udp, the mix, 3 members, 1 client, N = 1
python3 analysis/adp/campaign.py run groupl-xl170 --dry-run         # the commands of the grid
python3 analysis/adp/campaign.py run groupl-xl170 --coarse          # five points per curve first
python3 analysis/adp/campaign.py run groupl-xl170                    # the rest, into results/adp/groupl-xl170/
```

The coarse pass shows where one client saturates. When its knee is far from 16 operations in flight, pass the knee
as `--depth` to the full run.

AF_XDP on the r320 needs the single RX queue first (`just tune groupl-r320`), and the InfiniBand series needs the
IPoIB plane (`just rdma groupl-r320`):

```sh
just tune groupl-r320
just rdma groupl-r320
python3 analysis/adp/campaign.py run groupl-r320 --ipoib
```

A point whose result file exists is skipped, so an interrupted campaign is resumed by running the same command. A
subset runs with `--backends`, `--servers`, `--workloads` and `--reads` (`--reads ranked fast` adds the fast read).

## The table and the figures

```sh
python3 analysis/adp/campaign.py table results/adp/groupl-xl170 results/adp/groupl-r320 --csv results/adp/adp.csv
uv run --with matplotlib python3 analysis/adp/campaign.py plot results/adp/adp.csv results/adp/figures
```

The per-point directories (the latency dumps and the logs) are not in git. Without them, `table` takes the records'
own percentiles, the worst client's for several clients, sets `source` to `lines` and says so on stderr.

The throughput of a point is the sum of its clients' throughputs. Its median and 99th percentile are over every
operation of every client's latency dump. The column `loaded` is `yes` when every client was loading before any
client's window opened; `table` names on stderr every point where it is `no`. Each preset gets one grid per read path, `adp-<preset>-ranked.pdf`: rows are
the workloads, columns the member counts, one color per backend, the median solid and the 99th percentile dashed.
It also gets the unloaded latency against the member count, `adp-<preset>-unloaded.pdf`.

## On one host

```sh
python3 analysis/adp/local.py build/release/examples/adp_ycsb /tmp/adp-local
python3 analysis/adp/local.py build/release/examples/adp_ycsb /tmp/adp-local --workloads read mixed --reads fast
python3 analysis/adp/local.py build/release/examples/adp_ycsb /tmp/adp-one --servers 3 --points 1x1 2x64
python3 analysis/adp/campaign.py table /tmp/adp-local --csv /tmp/adp-local.csv
```

Every process shares the host's cores and the loopback, so these numbers check the pipeline and the protocol's
counters, not a backend.

## The report

[`report/`](../../report/) holds the report of the project. `report/make_tables.py <csv> ...` writes its tables
under `report/generated/` and its figures under `report/figures/`. It also reads the outputs of the three scripts
above, saved as `report/generated/local-{abd-comparison,contention,ablation}.txt`. `make -C report` builds the PDF.
A CloudLab figure the campaign has not produced yet shows as a pending box.

```sh
bash analysis/adp/compare_abd.sh > report/generated/local-abd-comparison.txt
bash analysis/adp/contention.sh  > report/generated/local-contention.txt
bash analysis/adp/ablation.sh    > report/generated/local-ablation.txt
python3 report/make_tables.py results/adp/local/adp-local.csv results/adp/adp.csv
make -C report
```
