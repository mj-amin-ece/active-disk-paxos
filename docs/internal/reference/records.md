# Record lines

!!! info "Source of truth"
    Every print of a `PREFIX key=value` line in
    [`examples/*.cpp`](https://github.com/swystems/commpass/tree/main/examples) and in `examples/clean/c_abd.cpp`.
    The shared printers are `examples/protocols/bench.h`, `examples/protocols/fd_core.h`,
    `examples/protocols/vr_replica.h`, `examples/clean/fd_harness.h` and `examples/clean/vr_harness.h`.
    `tools/kill_after_ready.py` prints `KILL-AT`.
    The parsers are under
    [`cloudlab/tools/records/`](https://github.com/swystems/commpass/tree/main/cloudlab/tools/records),
    tested by `cloudlab/tests/test_records.py`.

The benchmark programs report through **record lines**.
A record line is one line on stdout: a `PREFIX` of capital letters and dashes, then `key=value` fields separated by
single spaces.
The *shape* of a record is its prefix and the ordered list of its keys.
The Ansible plays assert on these lines, and the analysis scripts parse them.

## The records and their parsers

The parser names are relative to `cloudlab/tools/`.

| Record | Printed by | Parser |
|---|---|---|
| `VR-RESULT` | `vr`, `c_vr` | `records.vr.parse_result` |
| `VR-CLIENT-TIMEOUT:` | `vr`, `c_vr` | `records.vr.parse_client_timeout` |
| `DSM-RESULT` | `abd`, `abd_message`, `abd_onesided`, `abd_classic`, `abd_ycsb`, `c_abd` | `records.dsm.parse_result` |
| `DSM-READY` | `abd` | `records.dsm.parse_ready` |
| `DSM-PEERS` | `abd` | `records.dsm.parse_peers` |
| `LOAD-RESULT` | `register_load` | `records.load.parse_result` |
| `ADP-RESULT` | `adp_ycsb` | `records.common.parse_line` |
| `DP-RESULT` | `dp_ycsb` | `records.common.parse_line` |
| `FD-CONFIG` | `fd`, the four clean probes | `records.fd.parse` |
| `FD-DEATH-PLANNED` | `fd` | `records.fd.parse` |
| `FD-SUSPECT` | `fd` | `records.fd.parse` |
| `FD-FAILURE-RECV` | `fd` | `records.fd.parse` |
| `FD-PROBE` | `fd` | `records.fd.parse` |
| `FD-FP-COUNT` | `fd`, the four clean probes | `records.fd.parse` |
| `FD-GAP-HIST` | `fd`, the four clean probes | `records.fd.parse` |
| `FD-FP-SUMMARY` | `fd`, the four clean probes | `records.fd.parse` |
| `ATOMIC-SMOKE` | `atomic` | `records.atomic.parse` |
| `ATOMIC-BATCH` | `atomic` | `records.atomic.parse` |
| `ATOMIC-INFLIGHT` | `atomic` | `records.atomic.parse` |
| `PRIM-RESULT` | `primitives` | `records.primitives.parse` |
| `PRIM-SKIP` | `primitives` | `records.primitives.parse` |
| `PRIM-DONE` | `primitives` | `records.primitives.parse` |
| `KILL-AT` | `tools/kill_after_ready.py` | `records.common.parse_line` |

The programs whose name starts with `c_` are the clean programs under `examples/clean/`.

`records/common.py` is the generic parser.
`parse_line` returns a `Record`, the prefix and the fields in print order, and `Record.shape()` returns the shape.
A line is a record when its prefix is capital letters with at least one dash and every later word is `key=value`.
Any other line parses to `None`: a banner such as `node1: backend UDP flags=`, or `VR-CLIENT-TIMEOUT:` with its
colon.
The other modules type the fields of one family each, as dataclasses.

`cloudlab/tests/test_records.py` parses a sample line of every typed family.
One of its tests checks that this page names the prefixes the test lists.

With `results_file` set, a benchmark play writes every record line of the run into one
[result file](results.md), parsed by the generic parser.
`commpass-cloudlab fold-accept` compares the shapes of two runs from their result files.

## VR (`vr`)

Every client node prints one `VR-RESULT` line to stdout when its closed loop completes.
`vr` prints it from `ClientNode::run` in `examples/protocols/vr_replica.h`.
`c_vr` prints the same shape from `print_result` in `examples/clean/vr_harness.h`.

| Key | Unit | Meaning |
|---|---|---|
| `backend` | name | the registered name of the backend that ran: `UDP`, `AF_XDP`, `RDMA` or the name of an example backend |
| `requests` | count | the requests this node completed: the `<requests>` word |
| `load` | count | the logical clients on this node: the `<load>` word |
| `client_node` | index | this node among the client nodes, from 0 |
| `clients` | count | the client nodes of the run |
| `retransmit_ms` | ms | the retransmit timeout of a client: the `<retransmit_ms>` word |
| `throughput_ops` | requests per second | `requests` over the seconds of the closed loop |
| `p50_us` | µs | the median round trip, the first tenth of the samples dropped as warm-up |
| `p99_us` | µs | the 99th percentile of the same samples |
| `p999_us` | µs | the 99.9th percentile of the same samples |
| `max_us` | µs | the longest of the same samples |
| `mean_us` | µs | the mean of the same samples |

Every flag set of `vr` prints the same shape, and the record does not name the flags.
The banner line `<name>: backend <X> flags=<flags>` does.

A client whose load is not complete 600 s after its start prints `VR-CLIENT-TIMEOUT: completed <n>/<requests>`.
The line goes to stderr, and the client then exits with `_Exit(2)`.
The colon keeps it from being a record: `records.vr.parse_client_timeout` reads it into `ClientTimeout`.

A view change adds no record.
A replica logs `vr: view change: view N → N+1 (primary …)` at WARNING, the default level of the process.
The `vr f=1, primary killed` cells assert that line in the log of a surviving replica.

Consumers:

- [`ansible/commpass/vr.yaml`](https://github.com/swystems/commpass/blob/main/ansible/commpass/vr.yaml) asserts at
  least one `VR-RESULT` line on every client node.
- `analysis/milestone/figures/figures.py` reads `throughput_ops`, `p50_us` and `p99_us` from the result files.

## Registers (`DSM-*`)

### `DSM-RESULT`

One prefix carries three shapes.
A measuring node prints its line once, to stdout, after its load.

| Printed by | Keys, in order |
|---|---|
| `abd` | `role` `node` `backend` `mode` [`fabric`] `ops` `fast_reads` `thr_ops_s` `p50_us` `p99_us` `p999_us` |
| `abd_message`, `abd_onesided`, `c_abd` | `role` `node` `backend` `mode` `ops` `fast_reads` `thr_ops_s` `p50_us` `p99_us` `p999_us` |
| `abd_classic` | `role` `node` `backend` `mode` `port` `workload` `servers` `registers` `payload` `ops` `warmup` `gets` `updates` `fast_reads` `thr_ops_s` `p50_us` `p99_us` `p999_us` `get_p50_us` `get_p99_us` `get_p999_us` `upd_p50_us` `upd_p99_us` `upd_p999_us` |
| `abd_ycsb` | `role` `node` `backend` `mode` `member_role` `port` `workload` `registers` `dist` `payload` `ops` `warmup` `gets` `updates` `fast_reads` `thr_ops_s` `p50_us` `p99_us` `p999_us` `get_p50_us` `get_p99_us` `get_p999_us` `upd_p50_us` `upd_p99_us` `upd_p999_us` |

The keys every shape prints:

| Key | Unit | Meaning |
|---|---|---|
| `role` | letter | `w` for a writer, `r` for a reader, `c` for a client of `abd_classic` or `abd_ycsb` |
| `node` | name | the node that printed the line |
| `backend` | word | the `<backend>` word of the command line; `abd_onesided` always prints `rdma` |
| `mode` | word | the `<mode>` word of the command line: `auto`, `message` or `onesided`. `abd_message` always prints `message`, `abd_onesided` `onesided` and `abd_classic` `classic`. |
| `ops` | count | the measured operations |
| `fast_reads` | count | the reads that completed in one round trip, without a write-back |
| `thr_ops_s` | operations per second | `ops` over the seconds of the loop, printed without decimals |
| `p50_us` | µs | the median latency of an operation, printed with two decimals |
| `p99_us` | µs | the 99th percentile |
| `p999_us` | µs | the 99.9th percentile |

`fabric` is `roce` or `infiniband`: the link layer of the RDMA port.
Only `abd` prints it, and only when the backend that ran is RDMA.

The keys `abd_classic` and `abd_ycsb` add:

| Key | Unit | Meaning |
|---|---|---|
| `member_role` | word | `member` or `client`: the membership role of the process. Only `abd_ycsb` prints it. |
| `port` | port number | the `<port>` word of the command line |
| `workload` | percent | the share of gets in the mix: the `<get_pct>` word |
| `servers` | count | the replicas of the register. Only `abd_classic` prints it. |
| `registers` | count | the registers of the run; `abd_classic` always prints `1` |
| `dist` | word | `zipf` or `uniform`: how the keys are drawn. Only `abd_ycsb` prints it. |
| `payload` | bytes | the size of a value; `abd_classic` always prints `2` |
| `warmup` | count | the operations run before the clock starts. No other field counts them. |
| `gets` | count | the measured gets |
| `updates` | count | the measured updates |
| `get_p50_us`, `get_p99_us`, `get_p999_us` | µs | the three percentiles over the gets |
| `upd_p50_us`, `upd_p99_us`, `upd_p999_us` | µs | the three percentiles over the updates |

`records.dsm.Result` carries the union of the three shapes, and a field a shape does not print is `None`.
`abd_classic` and `abd_ycsb` also write one `kind,us` row per operation to `<dump_dir>/<node>.csv`.
`examples/protocols/latency_dump.h` writes that file.

### `DSM-READY`

Every node of `abd` prints `DSM-READY node=<name> role=<w|r|p> backend=<word> mode=<word>` once.
It prints the line after discovery and the creation of the register, before it serves or loads.

| Key | Unit | Meaning |
|---|---|---|
| `node` | name | the node that printed the line |
| `role` | letter | `w` for a writer, `r` for a reader, `p` for a passive replica |
| `backend` | word | the `<backend>` word of the command line |
| `mode` | word | the `<mode>` word of the command line |

The line goes to stdout, so it prints at every log level.
The killed-replica cells time their kill from the line of the replica they kill.
`records.dsm.parse_ready` returns `records.dsm.Ready`.

### `DSM-PEERS`

After its `DSM-RESULT` line, every writer and reader of `abd` prints `DSM-PEERS replicas=<n> unreachable=<k>`.

| Key | Unit | Meaning |
|---|---|---|
| `replicas` | count | the size of the cluster. Every node of `abd` is a replica. |
| `unreachable` | count | the remotes whose `reachable()` flag reads false when the load ends |

An RDMA completion with an error status marks a remote unreachable.
The register engine marks a replica that stays silent on the message plane, and takes that mark back at its next
frame.
`records.dsm.parse_peers` returns `records.dsm.Peers`.

### Consumers

- `dsm.yaml` waits for one `DSM-RESULT` line per active node and asserts it.
- With `kill_node` set, `dsm.yaml` asserts one `DSM-PEERS` line ending in `unreachable=1` on every active node.
- `abd_ycsb.yaml` reads the `DSM-RESULT` lines from the log of each client process.
- `tools/two_proc_smoke.sh` checks `member_role=`, `port=`, `ops=` and `warmup=` in the lines.
- `analysis/milestone/figures/figures.py` reads `role`, `thr_ops_s`, `p50_us`, `p99_us` and `fabric`.

## Register load (`LOAD-RESULT`)

`register_load` prints one `LOAD-RESULT` line per client node, to stdout, after its closed loop.

| Key | Unit | Meaning |
|---|---|---|
| `role` | letter | always `c` |
| `node` | name | the node that printed the line |
| `backend` | word | the `<backend>` word of the command line |
| `mode` | word | `message` or `onesided`: the plane of the register |
| `op` | word | `read`, `write` or `cas`: the primitive the loop issues |
| `target` | word | `one`, `self` or `spread`: which replica each operation names |
| `ops` | count | the operations of the loop |
| `swapped` | count | the CASes that swapped; 0 for the other two primitives |
| `thr_ops_s` | operations per second | `ops` over the seconds of the loop, printed without decimals |
| `p50_us` | µs | the median latency of an operation, printed with two decimals |
| `p99_us` | µs | the 99th percentile |
| `p999_us` | µs | the 99.9th percentile |

Consumer: `load.yaml` asserts one `LOAD-RESULT` line on every client.

## Active Disk Paxos (`ADP-RESULT`)

`adp_ycsb` prints one `ADP-RESULT` line per client process, to stdout, after its measured window.
The window opens after `warmup` completions and at least 3 s of load, and the process keeps its load on after the
line until it is reaped. The three wall-clock fields let a reader check that every client was loading before any
window opened.
The generic parser reads it; it has no typed parser of its own.

| Key | Unit | Meaning |
|---|---|---|
| `role` | letter | always `c` |
| `node` | name | the process that printed the line: its name in the peer list |
| `backend` | word | the `<backend>` word of the command line |
| `member_role` | word | always `client`: members print no line |
| `port` | port | the port of the process |
| `replicas` | count | the member nodes, which hold the register |
| `workload` | percent | `<get_pct>`: 100 is only reads, 0 only writes |
| `registers` | count | the size of the key set |
| `dist` | word | `zipf` or `uniform` |
| `reads` | word | `ranked` or `fast`: the read path |
| `outstanding` | count | the operations the process keeps in flight |
| `payload` | bytes | the value size |
| `ops` | count | the measured operations |
| `warmup` | count | the completions before the window may open; the warm-up also lasts at least 3 s |
| `gets` | count | the measured reads |
| `updates` | count | the measured writes |
| `fast_reads` | count | the reads of the window that ended on their survey |
| `aborts` | count | the attempts of the window that aborted |
| `aborts_per_op` | ratio | `aborts` over the operations completed in the window; each abort waited a random backoff |
| `refreshes_per_op` | ratio | the attempts that restarted at once with a higher rank: past a finished operation's rank (a refresh), or on the first doomed round after a backoff (a catch-up) |
| `rounds_per_op` | ratio | the compare-and-swap rounds over the operations completed in the window; 2 is the minimum of a ranked operation |
| `load_start_ms` | ms since the epoch | when the process started its load (the wall clock) |
| `window_start_ms` | ms since the epoch | when its window opened |
| `window_end_ms` | ms since the epoch | when its last measured operation completed |
| `window_ops` | count | the operations completed in the window, measured or not: the counts and `thr_ops_s` are over them |
| `window_ms` | ms | the window's length on the steady clock |
| `thr_ops_s` | operations per second | the operations completed in the window over its seconds |
| `p50_us`, `p99_us`, `p999_us` | µs | the percentiles of every measured operation |
| `get_p50_us`, `get_p99_us`, `get_p999_us` | µs | the same over the reads |
| `upd_p50_us`, `upd_p99_us`, `upd_p999_us` | µs | the same over the writes |
| `max_us` | µs | the slowest measured operation |

Consumers: `adp_ycsb.yaml` asserts one `ADP-RESULT` line per client process, and `analysis/adp/campaign.py` reads
`thr_ops_s`, `aborts_per_op`, `refreshes_per_op`, `rounds_per_op` and the three wall-clock fields.

## Disk Paxos (`DP-RESULT`)

`dp_ycsb`, the benchmark of the project's bonus, prints one `DP-RESULT` line per client process, after its measured
window, the way `adp_ycsb` prints its record. The generic parser reads it; it has no typed parser of its own. Its keys
are those of `ADP-RESULT`, with these differences:

| Key | Unit | Meaning |
|---|---|---|
| `disks` | count | the member nodes, which hold the blocks (`replicas` in `ADP-RESULT`) |
| `clients` | count | the client processes of the peer list, one block each per key |
| `keys` | count | the size of the key set (`registers` in `ADP-RESULT`) |
| `rounds_per_op` | ratio | the rounds that sent requests over the operations completed in the window; 4 is the minimum with other clients, 2 alone |

It has no `reads`, `fast_reads` or `refreshes_per_op`: Disk Paxos has one read path and no refresh.

## Failure detectors (`FD-*`)

`examples/fd.cpp` prints the lines that `examples/protocols/fd_core.h` builds.
Each of the twenty-four rows of `fd::VARIANTS` has its own `variant` token and its own optional fields.
The [examples page](../examples.md#the-failure-detectors-fd) gives the flags of each row.

An **operational** run takes its intervals in milliseconds and prints these records:

| Record | When | Keys, in order |
|---|---|---|
| `FD-CONFIG` | once, before the detector starts | `node` `index` `n` `variant` `hb_ms` `check_ms` `isolation` `backend` `t_real_ns` `t_steady_ns` |
| `FD-DEATH-PLANNED` | once, on a node given a `<die_after_ms>` above zero | `t_real_ns` `t_steady_ns` |
| `FD-SUSPECT` | when the node suspects a monitored peer | `pred` `name` `t_real_ns` `t_steady_ns` [`last_hb_real_ns`] `last_hb_steady_ns` [`pred_hb`] [`read_error`] |
| `FD-FAILURE-RECV` | on the first FAILURE notice about a peer | `idx` `name` `from` `t_real_ns` `t_steady_ns` |
| `FD-PROBE` | on every clock-probe reply, with `--sender threads` | `peer` `offset_ns` `rtt_ns` |

A **probe** (`--probe`) takes its intervals in microseconds and runs for `<run_s>` seconds.
It prints these records, then the loop stops and the program returns 0:

| Record | When | Keys, in order |
|---|---|---|
| `FD-CONFIG` | once, before the probe starts | `node` `index` `n` `variant` `hb_us` `check_us` or `timeout_us` [`links`] `isolation` `backend` `t_steady_ns` |
| `FD-FP-COUNT` | every fifth second of the run | `fp` `elapsed_s` |
| `FD-GAP-HIST` | once, after the run | `variant` `links` `obs_s` `min_us` `bpd` `under` `over` `data` |
| `FD-FP-SUMMARY` | once, last | `variant` `hb_us` `check_us` or `timeout_us` [`links`] `fp` `elapsed_s` `fp_per_min` |

The keys of the eight records:

| Key | Unit | Meaning |
|---|---|---|
| `node` | name | the node that printed the line |
| `index` | index | the position of the node in the peer list |
| `n` | count | the nodes of the run |
| `variant` | token | the row of `fd::VARIANTS`, as the two tables below list it |
| `hb_ms` | ms | the heartbeat period of an operational run, as typed |
| `check_ms` | ms | the second interval of an operational run, as typed. Every operational row uses this key. |
| `hb_us` | µs | the heartbeat period of a probe, as typed |
| `check_us`, `timeout_us` | µs | the second interval of a probe, as typed. The row decides which of the two keys names it. |
| `links` | count | the peers the node monitors: 1 on a ring, `n` minus 1 in the all-to-all |
| `isolation` | word | `none`, `balanced` or `high`: the isolation level |
| `backend` | name | the registered name of the backend that ran |
| `t_real_ns` | ns since the epoch | the system clock at the event. In `FD-DEATH-PLANNED` it is the planned kill time. |
| `t_steady_ns` | ns | the steady clock at the event. In `FD-DEATH-PLANNED` it is the planned kill time. |
| `pred`, `idx` | index | the position of the suspected peer in the peer list |
| `name` | name | the suspected peer |
| `from` | name | the sender of the FAILURE notice |
| `last_hb_real_ns` | ns since the epoch | the system clock at the last heartbeat from the peer |
| `last_hb_steady_ns` | ns | the steady clock at the last heartbeat or counter change. The read and register planes print the detection time. |
| `pred_hb` | counter value | the last heartbeat counter the monitor saw from the peer |
| `read_error` | flag | `1` when a failed read raised the suspicion; absent otherwise |
| `peer` | name | the node that answered the clock probe |
| `offset_ns` | ns, signed | the peer's system clock minus the probe's midpoint on the local system clock |
| `rtt_ns` | ns | the round trip of the clock probe on the steady clock |
| `fp` | count | the false positives counted so far |
| `elapsed_s` | s | the seconds into the run; the length of the run in `FD-FP-SUMMARY` |
| `fp_per_min` | per minute | `fp` over the length of the run, scaled to one minute |
| `obs_s` | s | the seconds observed: the length of the run |
| `min_us` | µs | the lower edge of the first bucket: 10 |
| `bpd` | count | the buckets per decade: 20 |
| `under` | count | the gaps below `min_us` |
| `over` | count | the gaps beyond the last bucket, which ends at 10 s |
| `data` | list | `bucket:count` pairs joined by commas, the empty buckets left out |

The clock probe leaves every 100 ms and goes to the other nodes in turn.

The operational rows all print `check_ms` and never `links`.
They differ in the optional fields of `FD-SUSPECT`:

| Name | `variant` | Optional fields of `FD-SUSPECT` |
|---|---|---|
| `ukharon` | `poll` | `last_hb_real_ns`, `pred_hb` |
| `ukharon_timeout` | `timeout` | `last_hb_real_ns`, `pred_hb` |
| `ukharon_st` | `st` | `pred_hb` |
| `fide` | `fide` | none |
| `ukharon_passive` | `passive` | `pred_hb` |
| `fide_passive` | `fide_passive` | `pred_hb` |
| `ukharon_pull` | `pull` | `pred_hb`, and `read_error=1` on a failed read |
| `ukharon_pure` | `pure` | `pred_hb` |
| `ukharon_reg` | `reg` | `pred_hb`, and `read_error=1` on a failed read |
| `fide_reg` | `fide_reg` | `pred_hb`, and `read_error=1` on a failed read |

The probe rows differ in the key of the second interval and in where they print `links`.
`FD-GAP-HIST` prints `links` on every row.

| Name | `variant` | Second interval | `links` in `FD-CONFIG` | `links` in `FD-FP-SUMMARY` |
|---|---|---|---|---|
| `ukharon_fp` | `fp_poll` | `check_us` | no | no |
| `ukharon_fp_timeout` | `fp_timeout` | `timeout_us` | no | no |
| `ukharon_mcast_fp` | `ukharon_mcast_fp` | `timeout_us` | no | no |
| `ukharon_passive_fp` | `fp_passive` | `check_us` | no | no |
| `ukharon_pull_fp` | `fp_pull` | `check_us` | no | no |
| `ukharon_pure_fp` | `fp_pure` | `check_us` | no | no |
| `ukharon_tpure_fp` | `fp_tpure` | `check_us` | no | no |
| `ukharon_reg_fp` | `fp_reg` | `check_us` | no | no |
| `fide_fp_timeout` | `fide_fp_timeout` | `timeout_us` | yes | yes |
| `fide_mcast_fp` | `fide_mcast_fp` | `timeout_us` | yes | yes |
| `fide_passive_fp` | `fp_fide_passive` | `check_us` | no | yes |
| `fide_pull_fp` | `fp_fide_pull` | `check_us` | no | yes |
| `fide_pure_fp` | `fp_fide_pure` | `check_us` | yes | yes |
| `fide_reg_fp` | `fp_fide_reg` | `check_us` | no | yes |

The four clean probes print the probe records through `examples/clean/fd_harness.h`.
They print `links` in `FD-CONFIG` and in `FD-FP-SUMMARY` on every run, and end with `_Exit(0)`.

| Program | `variant` | Second interval |
|---|---|---|
| `c_ufd_two_sided` | `fp_poll` | `check_us` |
| `c_ufd_onesided_read` | `fp_pull` | `check_us` |
| `c_fide_onesided_write` | `fp_fide_passive` | `check_us` |
| `c_fide_multicast` | `fide_mcast_fp` | `timeout_us` |

`records.fd.parse` returns one dataclass per prefix.
It scales the millisecond fields to microseconds as `hb_us` and `x_us`.
Its `x_name` field says whether the second interval is `check` or `timeout`.
The suite `FdRecordShapes` of `examples/protocols/tests/fd_core_test.cpp` pins the shapes that `fd_core.h` builds.

Consumers:

- `ukharon.yaml` asserts `FD-CONFIG` and no `what()` in the log of every ring node.
- `ukharon_fp.yaml` asserts `FD-FP-SUMMARY` in the log of every probe node.
- `analysis/milestone/figures/figures.py` reads `fp`, `elapsed_s` and `links` from `FD-FP-SUMMARY`.
  It takes `links` from `FD-CONFIG` when the summary has none.
- `analysis/milestone/fd_latency.py` reads `t_real_ns` from `FD-DEATH-PLANNED` and from `FD-SUSPECT`.

## Atomics smoke (`ATOMIC-*`)

`examples/atomic.cpp` prints two sentences and three records, all to stdout.
The first peer is the target and the second is the initiator.

| Line | Printed by | Keys, in order |
|---|---|---|
| `ATOMIC-SMOKE unsupported (backend=<X>, one-sided atomics unavailable on this device)` | either node, which then exits 1 | none: a sentence, not a record |
| `ATOMIC-SMOKE target idling (atomic_words=<n>)` | the target | none: a sentence, not a record |
| `ATOMIC-SMOKE` | the initiator, after the blocking verbs | `before` `after` `final` `ok` |
| `ATOMIC-BATCH` | the initiator, after the posted operations | `self_before` `self_after` `remote_word0` `remote_word9` `written` `neighbour` `self_written` `ok` |
| `ATOMIC-INFLIGHT` | the initiator, after four reads posted at once | `target` `posted` `completed` `ok` |

Every value is an unsigned integer in decimal, except `target`.

| Record | Key | Meaning |
|---|---|---|
| `ATOMIC-SMOKE` | `before` | what the CAS of the target's word 0 from 0 to 42 saw: 0 expected |
| `ATOMIC-SMOKE` | `after` | word 0 read after the CAS: 42 expected |
| `ATOMIC-SMOKE` | `final` | word 0 read after the write of 7: 7 expected |
| `ATOMIC-SMOKE` | `ok` | `1` when the three values are the expected ones, else `0` |
| `ATOMIC-BATCH` | `self_before` | what the loopback CAS of the initiator's word 1 saw: 0 expected |
| `ATOMIC-BATCH` | `self_after` | that word read after the CAS: 99 expected |
| `ATOMIC-BATCH` | `remote_word0` | word 0 of the target: 7 expected |
| `ATOMIC-BATCH` | `remote_word9` | word 9 of the target, which nobody writes: 0 expected. The 9 in the key is the word index. |
| `ATOMIC-BATCH` | `written` | word 5 of the target after the posted write: 11259375 expected |
| `ATOMIC-BATCH` | `neighbour` | word 6 of the target, next to the written one: 0 expected |
| `ATOMIC-BATCH` | `self_written` | word 2 of the initiator after the loopback write: 11259375 expected |
| `ATOMIC-BATCH` | `ok` | `1` when every completion succeeded and every value is the expected one, else `0` |
| `ATOMIC-INFLIGHT` | `target` | the name of the target |
| `ATOMIC-INFLIGHT` | `posted` | the reads of word 0 posted at once: 4 |
| `ATOMIC-INFLIGHT` | `completed` | the completions that arrived within 5 s |
| `ATOMIC-INFLIGHT` | `ok` | `1` when all four completed and each read 7, else `0` |

`records.atomic.parse` returns `Smoke`, `Batch` or `Inflight`.
The `kind` of a `Smoke` is `unsupported`, `idle` or `result`.

Consumer: `atomic.yaml` shows the lines and fails on a non-zero exit code.
With `inflight=true` it also asserts one `ATOMIC-INFLIGHT` line ending in `ok=1`.
The `atomics, four in flight [rdma]` cell sets that variable.

## The baseline's primitives (`PRIM-*`)

`examples/primitives.cpp` runs on three nodes: the first is the initiator and the other two respond.
The initiator prints one line per primitive, then `PRIM-DONE`.

| Record | When | Keys, in order |
|---|---|---|
| `PRIM-RESULT` | once per primitive it timed | `primitive` `backend` `power` `n` `p50_us` `p99_us` |
| `PRIM-SKIP` | once per primitive it could not time | `primitive` `reason` [`completed`] |
| `PRIM-DONE` | once, last | `primitives` |

| Key | Unit | Meaning |
|---|---|---|
| `primitive` | word | one of the nine primitives in the next table |
| `backend` | name | the registered name of the backend that ran |
| `power` | word | the `--power` word: `auto`, `high`, `balanced` or `low`. It is `balanced` without the option. |
| `n` | count | the round trips the percentiles cover |
| `p50_us` | µs | the median round trip |
| `p99_us` | µs | the 99th percentile |
| `reason` | word | why the primitive was not timed, as the last table lists |
| `completed` | count | the round trips completed before the stall. Only `reason=stall` prints it. |
| `primitives` | count | the primitives the run timed |

| `primitive` | What is timed |
|---|---|
| `send` | a send answered by the send of a receive routine |
| `send_w8` | the same with eight round trips in flight |
| `ack` | a send answered by the `ack` routine |
| `quorum` | a send to both responders, counted by the keyed `quorum` |
| `ack_kernel`, `quorum_kernel` | the kernel-side twins of the two, when the initiator supports kernel-side routines |
| `read`, `write`, `cas` | the one-sided verbs on a word of the first responder, on a backend with a one-sided plane |

| `reason` | When |
|---|---|
| `no-reply` | the first round trip got no answer within 2 s |
| `stall` | a later round trip got no answer within 2 s of the last one |
| `no-offload` | the initiator supports no kernel-side routines: printed for `ack_kernel` and `quorum_kernel` |
| `no-one-sided` | the backend has no one-sided plane: printed for `read`, `write` and `cas` |

`records.primitives.parse` returns `Result`, `Skip` or `Done`.

Consumers:

- `primitives.yaml` waits for the `PRIM-DONE` line of the initiator and asserts it.
- `analysis/milestone/actions_table.py` reads `PRIM-RESULT` from the result file.
  It reads the `perf stat` counters the wrapper of the play leaves beside that file.

## The killed-replica cells (`KILL-AT`)

`tools/kill_after_ready.py` prints `KILL-AT ready=<epoch> kill=<epoch> late_s=<s>` once, after its kill.
The run role launches it on the kill host as a second background command, with a log of its own.
It waits for the ready line in the log of the replica.
It sleeps to the write time of that line plus the delay asked, then sends SIGKILL to the program by name.

| Key | Unit | Meaning |
|---|---|---|
| `ready` | s since the epoch | the write time of the log when the ready line was first seen. It is `none` when the line never came within the wait. |
| `kill` | s since the epoch | the time of the kill |
| `late_s` | s | how far the kill fell after `ready` plus the delay asked. With `ready=none` it is the time waited. |

The ready line is `DSM-READY` in `dsm.yaml` and the banner `<name>: backend` in `vr.yaml`.
No module types the record: the generic parser reads it into the result file.

## Lines the matrix reads that are not records

`selected_backend` in `cloudlab/tools/matrix.py` reads the backend a run selected from the output of the play.
Its pattern is `backend:` followed by a name.
`pingpong` and `atomic` print `Discovery completed; backend: <X>`, and `discover` prints `Picked backend: <X>`.
The pattern also accepts `protocol:` in place of `backend:`.
The banners of `vr` and `fd` say `backend <X>` without the colon, so the pattern does not match them.

After its run `pingpong` prints one more line when one of four counters of `Backend::stats()` is not zero:
`pingpong: backend met <n> refused TX wake-up(s) (retried), <d> send(s) dropped, <e> send error(s), <r> receive error(s)`.
`run()` logs these conditions when it returns, and `pingpong` steps the loop itself, so it prints them.
The matrix does not read the line.
