# Result files

!!! info "Source of truth"
    [`cloudlab/tools/results.py`](https://github.com/swystems/commpass/blob/main/cloudlab/tools/results.py)
    holds the model, `assemble`, `load` and `summarize`.
    [`cloudlab/results/schema.json`](https://github.com/swystems/commpass/blob/main/cloudlab/results/schema.json)
    is the committed schema.
    The `results` subcommand is in
    [`cloudlab/tools/cli.py`](https://github.com/swystems/commpass/blob/main/cloudlab/tools/cli.py).
    The role is
    [`ansible/roles/commpass_run/`](https://github.com/swystems/commpass/tree/main/ansible/roles/commpass_run).
    The tests are `cloudlab/tests/test_results.py` and `cloudlab/tests/test_run_role.py`.

A benchmark run writes **one result file**: JSON against a versioned schema, version 1.
The harness assembles it from the [record lines](records.md) of the programs and from what only the harness knows.
That is when and where the run happened, which tree and variables it used, and the state of the nodes.
The file adds to the record lines and keeps them as the programs printed them.

## Who writes it

The Ansible role
[`ansible/roles/commpass_run/`](https://github.com/swystems/commpass/tree/main/ansible/roles/commpass_run) writes
the file.
Its README names its variables and its four entry points: launch, collect, reap and write.
Eight plays use the role: `vr.yaml`, `dsm.yaml`, `load.yaml`, `abd_ycsb.yaml`, `ukharon.yaml`, `ukharon_fp.yaml`,
`primitives.yaml` and `adp_ycsb.yaml`.

A play given `results_file=<path>` writes the file in its write step:

1. The step stages three JSON files beside the result: the output of every host, the probes and the variables.
2. It runs `commpass-cloudlab results assemble` on the controller, which creates the directory and writes the file.
3. It removes the staged files, whether the command succeeded or not.

A play that fails writes no file, because its assertions run before the write step.

For six of the plays, all but `primitives.yaml` and `adp_ycsb.yaml` (run by `analysis/adp/campaign.py`), the scenario matrix passes `results_file` for every cell.
The file sits beside the cell's log and takes its name from the cell:
`.matrix/<tier>/logs/vr_f_1_udp.json` for `vr f=1 [udp]`.

## The shape

```json
{
  "schema": 1,
  "run": {"started": "…Z", "finished": "…Z", "tier": "vm", "play": "vr.yaml",
          "variables": {"backend": "udp", "f": "1", "...": "...", "base_dir": "/vagrant", "build_preset": "debug"},
          "commit": "paper-2026-09-360-gacc5ca7", "dirty": false},
  "nodes": [{"name": "node1", "interface": "eth1", "driver": "virtio_net", "kernel": "6.8.0-64-generic",
             "rx_queues": 1, "tune_state": "default", "ipoib": false, "tuning": {"mtu": "1500", "...": "..."}}],
  "records": [{"host": "node4", "prefix": "VR-RESULT", "fields": {"backend": "UDP", "requests": "2000", "...": "..."}}],
  "raw": {"node4": {"stdout": "node4: backend UDP flags=\nVR-RESULT backend=UDP …", "stderr": "", "rc": 0},
          "node1": {"stdout": "node1: backend UDP flags=", "stderr": "", "rc": null}},
  "probes": {"node1": {"cpu_before": "cpu  …", "cpu_after": "cpu  …", "ntp": "NTPSynchronized=yes"}}
}
```

The schema requires `run`, `nodes`, `records` and `raw`.
`schema` is the version, and `load` in `cloudlab/tools/results.py` refuses a file without it.

### `run`

| Field | Meaning |
|---|---|
| `started` | the clock of the controller at the launch, ISO 8601 in UTC |
| `finished` | the clock of the controller at the write step, in the same form |
| `tier` | the name of the tier: the stem of the last inventory source, `vm` on the VM. The matrix passes its own. |
| `play` | the file name of the play |
| `variables` | the variables the play records, as strings. A boolean is `true` or `false`, and a missing value is empty. |
| `commit` | `git describe --tags --always` of the controller checkout at write time; `unknown` outside a repository |
| `dirty` | whether that checkout had uncommitted changes |

The role adds `base_dir` and `build_preset` to `variables`.
They name the tree and the build that ran on the nodes, which `commit` does not.

### `nodes`

One entry per host of the run whose capabilities probe exists, in the order of the hosts.
[`ansible/commpass/capabilities.yaml`](https://github.com/swystems/commpass/blob/main/ansible/commpass/capabilities.yaml)
writes the probe to `<caps_dir>/<host>.json`: `.matrix/caps` by default, `.matrix/<tier>/caps` from the recipes.
A host without a probe is absent from `nodes` and present in `raw`.

| Field | Meaning |
|---|---|
| `name` | the host |
| `interface` | the cluster interface: the `iface` of the probe |
| `driver` | the driver of the NIC |
| `kernel` | the kernel release |
| `rx_queues` | the RX queue count of the NIC; 0 when the probe has none |
| `tune_state` | what the tuning play last applied; `unknown` when the probe has none |
| `ipoib` | whether the host has an IPoIB interface; false when the probe has none |
| `tuning` | the facts the tuning role changes, as strings: `mtu`, `governor` and the others the probe reads |

### `records`

Every record line of every host: its stdout first, then its stderr, the hosts in the order of `run_hosts`.
The generic parser `cloudlab/tools/records/common.py` reads the lines.

| Field | Meaning |
|---|---|
| `host` | the host that printed the line |
| `prefix` | the prefix of the record |
| `fields` | the fields as strings, in print order |

### `raw`

What each host printed, by host name.

| Field | Meaning |
|---|---|
| `stdout` | the foreground program's stdout, with the host's background logs after it. On a host with no foreground program it is the background logs alone. |
| `stderr` | the stderr of the foreground program; empty without one |
| `rc` | the exit code of the foreground program; null without one |

A host whose program never started has an empty `stdout` and no record.

### `probes`

The snapshots of the role, by host name, when the play sets `run_probes`.
The field is optional in the schema, and a play without probes writes it empty.
`vr.yaml` and `ukharon.yaml` set `run_probes`.

| Field | Meaning |
|---|---|
| `cpu_before` | the `cpu` lines of `/proc/stat` before the run |
| `cpu_after` | the same lines after the run, before the reap |
| `ntp` | the clock-sync state: the `Server` and `Offset` lines of `timedatectl timesync-status`, else `NTPSynchronized=yes` or `NTPSynchronized=no`. It is empty when the host prints neither. |

`run_probe_before` says when the role takes the first snapshot.
`launch` is the default, and the window covers the whole run.
`collect` takes it after the play's launch and pause, so the window of `vr.yaml` covers the clients' load only.

### The schema file

The JSON Schema is generated from the Pydantic model of `cloudlab/tools/results.py`.
It is committed at
[`cloudlab/results/schema.json`](https://github.com/swystems/commpass/blob/main/cloudlab/results/schema.json).
`commpass-cloudlab results schema` prints it, and `--output <path>` writes it to a file.
`test_the_committed_schema_is_the_generated_one` in `cloudlab/tests/test_results.py` compares the two.

## Who reads it

```sh
cd cloudlab
uv run commpass-cloudlab results validate ../.matrix/vm/logs/vr_f_1_udp.json
# valid: schema 1, 1 records, 4 hosts, 4 nodes
uv run commpass-cloudlab results summarize ../.matrix/vm/logs/vr_f_1_udp.json --family VR-RESULT
# ## VR-RESULT
# host   backend  requests  load  client_node  clients  retransmit_ms  throughput_ops  p50_us   p99_us   …
# node4  UDP      2000      1     0            1        10             6423            153.608  199.062  …
uv run commpass-cloudlab results summarize ../.matrix/vm/logs/vr_f_1_udp.json --csv
# host,backend,requests,load,client_node,clients,retransmit_ms,throughput_ops,p50_us,p99_us,p999_us,max_us,mean_us
# node4,UDP,2000,1,0,1,10,6423,153.608,199.062,229.879,292.086,155.308
```

| Subcommand | What it does |
|---|---|
| `results assemble` | writes a result file from the staged files of the role. `--help` lists its options. |
| `results validate <file>` | loads the file and prints its schema version and its counts of records, hosts and nodes |
| `results summarize <file>` | prints the records of the file, one table per family |
| `results schema` | prints the JSON Schema |

`results summarize` prints one table per record family in the file.
The header is `host`, then the union of the family's keys in first-seen order.
A key a record lacks is a blank.
`--family <PREFIX>` keeps one family, and `--csv` prints CSV in place of the aligned table.
A `## <PREFIX>` line precedes each table, except a single table printed as CSV.
With nothing to print it says `no <PREFIX> records in <file>` and exits 0.
Without `--family` the message is `no records in <file>`.

`results validate` and `results summarize` exit 2 with the reason for a file they cannot load.
That is a missing file, a file with no `schema` field, or another schema version.

Two more tools read the files:

- `analysis/milestone/figures/figures.py` reads the records and the variables for the figures of the paper.
- `commpass-cloudlab fold-accept` compares the record shapes of two runs from their result files.
