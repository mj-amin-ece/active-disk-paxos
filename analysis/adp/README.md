# The Active Disk Paxos campaign

The benchmarks of the distributed systems project of group L ([`DS_PROJECT.md`](../../DS_PROJECT.md)): the
latency-throughput curves of the Active Disk Paxos register on CloudLab's xl170 and r320. The protocol is
[`examples/protocols/active_disk_paxos_core.h`](../../examples/protocols/active_disk_paxos_core.h), the program
[`examples/adp_ycsb.cpp`](../../examples/adp_ycsb.cpp) and the play
[`ansible/commpass/adp_ycsb.yaml`](../../ansible/commpass/adp_ycsb.yaml) (`just adp-ycsb`).

| File | What it does |
|---|---|
| `campaign.py` | the grid of the project, its runs on a preset, the CSV of the result files and the figures |
| `guard.py` | a campaign run on a preset that survives node resets and network changes: it re-tunes and resumes |
| `local.py` | the same grid on one Linux host, over UDP on the loopback or, with `--netns`, between network namespaces. It checks the pipeline; it does not measure a datacenter |
| `compare_abd.sh` | on the loopback, the unloaded comparison with the CAS-ABD of the repository (`abd_ycsb`) |
| `contention.sh` | on the loopback, two clients on only 8 registers, with the ranked read and the fast read |
| `ablation.sh` | on the loopback, the register without its refresh rule, without its catch-up and without its landing prediction |
| `starvation.sh` | on the loopback, two configurations where a key stays busy, ten runs each: the slowest operation and the window |
| `mutate.py` | the mutation testing of the core: each mutation alone, every test in a process of its own |
| `sweep.py` | rewrites the randomized test into a sweep of many seeds, replica counts and client counts (in a scratch clone) |
| `netns.sh` | the network namespaces of `local.py --netns`: one per process, joined by a bridge (`up`, `down`) |
| `backends.sh` | through the namespaces, the same points over UDP and AF_XDP, three times each: the protocol's counters per backend |
| `failure.sh` | on the loopback, a baseline, then one member killed in the middle of a window (checked), then two of three |

## The grid

- The backends `udp`, `afxdp` and `rdma`. On the r320, `--ipoib` adds `rdma` over the native InfiniBand port.
- 1, 3 and 5 member nodes of the seven, so 6, 4 and 2 client nodes.
- The workloads `read` (only reads), `write` (only writes of random values) and `mixed` (50 % of each).
- One curve per backend and member count. Its load ladder is in order of offered load. It starts with one client
  node at 1, 2, 4, 8 and 16 operations in flight. Then come 2, 3, ... client nodes at 16, and every client node at 32
  and 64. The depth of the multi-client rungs is `--depth` (16 by default).
- 1024 registers drawn uniformly, a 16-byte value, 50 000 measured operations per client after 5 000 of warm-up and
  at least 3 s of load. A client keeps its load on after its window until the play reaps it.

Two environment variables of `adp_ycsb` change a run. Both are off by default, as in the campaign. `ADP_SPIN` raises
every wait policy to busy polling. `ADP_BACKOFF=<base_us>,<cap_us>[,<reset_after>[,<shrink>[,<reset_abort_rate>]]]`
sets the backoff of every register. Without it, the window starts at 20 µs and doubles per abort up to 2 ms.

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
python3 analysis/adp/campaign.py run groupl-r320 --ipoib --pin-core 1
```

The tuning puts every NIC interrupt on CPU 0. An unpinned process that the scheduler places there runs a UDP or
AF_XDP point in a slow state. On the r320, a member on CPU 0 serves one client at 16 in flight at 20 kops/s and
800 µs, against 70 kops/s and 195 µs elsewhere. An unpinned grid is therefore bimodal: 11 of 30 repeated points
moved by more than 25 %. `--pin-core 1` pins every process to core 1, as Electrode pins its replica. RDMA spins:
unpinned, its three workloads differed by at most 1.33× at a point, against up to 3.5× for UDP. The pin is recorded in each result file, and a run refuses a directory whose results were taken
under another pin.

A point whose result file exists is skipped, so an interrupted campaign is resumed by running the same command. A
subset runs with `--backends`, `--servers`, `--workloads` and `--reads` (`--reads ranked fast` adds the fast read).

A long run goes through `guard.py`, which takes the campaign's arguments after `--`:

```sh
python3 analysis/adp/guard.py groupl-r320 --tune -- --ipoib --pin-core 1 --depth 4
python3 analysis/adp/guard.py groupl-xl170 -- --coarse
```

The guard repeats the campaign until every point is done. Before each attempt it waits for every node, applies
`just tune` (with `--tune`) and `just rdma` (with `--ipoib`), since neither survives a reboot. A node of the r320
reset itself several times during this campaign. After an attempt during which a node booted, the guard moves the
results written since that boot to `.matrix/adp-guard/set-aside/`, and the next attempt runs those points again.
It also gives the plays' SSH connections keepalives. Without them, a play over a network that went away (a laptop
that changed networks) waits for hours instead of failing its point.

## The table and the figures

```sh
python3 analysis/adp/campaign.py table results/adp/groupl-xl170 results/adp/groupl-r320 --csv results/adp/adp.csv
uv run --with matplotlib python3 analysis/adp/campaign.py plot results/adp/adp.csv results/adp/figures
```

The per-point directories (the latency dumps and the logs) are not in git. Without them, or when a point has fewer
dumps than clients, `table` takes the records' own percentiles. For several clients those are the worst client's.
It then sets `source` to `lines` and says so on stderr.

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

## Three backends without CloudLab

One VM runs UDP and AF_XDP between network namespaces: `bash analysis/adp/backends.sh` sets them up and runs both.
Soft-RoCE (`rdma_rxe`, in `linux-modules-extra`) does not cross namespaces on the kernel we used (6.8), so RDMA needs
one kernel per node: a cluster of VMs. With Lima, from a VM that holds the release build:

```sh
limactl stop cp
for n in cpa cpb cpc cpd; do limactl clone cp $n --cpus 3 --memory 6 --network lima:user-v2; limactl start $n; done
for n in cpa cpb cpc cpd; do limactl shell $n sudo sh -c 'modprobe rdma_rxe; rdma link add rxe0 type rxe netdev eth0'; done
```

An inventory under `ansible/inventories/` (git ignores it) names each VM by its SSH port and its user-v2 address:

```yaml
all:
  hosts:
    cpa: { ansible_host: 127.0.0.1, ansible_port: <port of cpa>, cluster_ip: <its eth0 address> }
    # cpb, cpc and cpd alike
  vars:
    ansible_user: <your user>
    ansible_ssh_private_key_file: ~/.lima/_config/user
    base_dir: /home/<your user>.guest/commpass
    build_preset: release
```

Then the campaign runs on it as on a CloudLab preset, with `--nodes` for the smaller cluster:

```sh
python3 analysis/adp/campaign.py run limavm --nodes 4 --servers 1 3 --workloads mixed
```

The VMs share the Mac's cores and talk through a user-space network, so these runs check the play, the campaign and the
backends end to end; they measure no backend.

## The report

[`report/short/`](../../report/short/) holds the 5-page report of the project (`make -C report/short`).
[`report/`](../../report/) holds the extended report. `report/make_tables.py <csv> ...` writes its tables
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
