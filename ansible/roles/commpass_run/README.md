# commpass_run

"Launch, collect, reap, write" for the benchmark plays (`vr.yaml`, `dsm.yaml`,
`load.yaml`, `abd_ycsb.yaml`, `ukharon.yaml`, `ukharon_fp.yaml`,
`primitives.yaml`). One role runs the programs and writes **one result
file** per run against the schema of
[`docs/internal/reference/results.md`](../../../docs/internal/reference/results.md)
through `commpass-cloudlab results assemble`. The file carries the commit, the
node state and the variables. The role leaves the record *lines* the programs
print as they are, and a play makes its assertions on the role's collected
output.

## The four entry points

A play includes them in order, with its own tasks in between where it needs
them (a kill mid-run, a pause for discovery before the clients start):

```yaml
- include_role: { name: commpass_run, tasks_from: launch }
- include_role: { name: commpass_run, tasks_from: collect }
- include_role: { name: commpass_run, tasks_from: reap }
- include_role: { name: commpass_run, tasks_from: write }
```

`tasks/main.yaml` runs the four back to back for a play with nothing in between.

| entry point | what it does | facts it leaves |
|---|---|---|
| `launch` | Validates the inputs and records the start time (the controller's clock). Kills every stale commpass example and waits for them to be gone, SIGKILL after 5 s. Every program binds the same port, so another play's leftover is in the way too. The kill acts on `run_hosts`, or on every host of the play with `run_reap_scope: all`. Takes the probes before (`run_probes`, at the launch by default) and clears this host's logs. Launches every command of `run_background_cmds` from one script as `setsid nohup stdbuf -oL -eL [env …] [chrt -f …] [taskset -c …] <cmd> > <run_log_dir>/<run_name>-<i>.log 2>&1 &`. A host's processes start milliseconds apart: the launch window the header of `abd_ycsb.yaml` describes. | `run_started`; `run_log_dir` and `run_logs` (this host's log paths, one per background command). A play reads them back, since a role default is invisible to the play's own tasks. Also `run_cpu_before`, `run_ntp`. |
| `collect` | Runs `run_foreground_cmd` under `timeout run_timeout`, line-buffered (registered, never a failure by itself). With no foreground it waits `run_wait_s`, or polls the host's logs every 2 s until `run_wait_for.count` lines start with `run_wait_for.prefix` (bounded by `run_timeout`). Then it takes the probes after, reads every background log (an absent log reads as empty) and leaves `run_output`. | `run_output = {stdout, stderr, rc}`: the foreground's output (its background logs appended), or the background logs as `stdout` with `rc` null. Also `run_cpu_after`. The register play (`dsm.yaml`) is the worked example of the wait. Every node runs in the background and each active node waits for its one `DSM-RESULT` line, so the run ends within seconds of the load. |
| `reap` | `pkill -x run_name` on `run_hosts`, or on every host of the play with `run_reap_scope: all` (a plain SIGTERM: never `ip link set xdp off`, see the file's comment) | none |
| `write` | When `results_file` is set, creates the result directory. Stages the raw output map, the probes map and `run_variables` in files beside the result. The variables gain `base_dir` and `build_preset`, the tree and the build that ran. Runs `results assemble` on the controller (an `argv`, never a shell line) with the start and finish times, the tier, the play and the caps directory. Removes the staged files whatever happened. | `run_finished`, `run_results_path` |

## The inputs

The defaults (`defaults/main.yaml`) name every variable. A play sets the
play-wide ones in its `vars` and the per-host command lines with `set_fact`
before `launch`:

| variable | meaning |
|---|---|
| `run_play` (required) | the play's file name, recorded in the result (`vr.yaml`) |
| `run_name` (required) | the name of the binary: the reap's `pkill -x` and the logs' name |
| `run_hosts` (required) | every participant; the role acts on no other host |
| `run_background_cmds` | per host: command lines launched in the background, relative to `base_dir` (`["./build/debug/examples/vr …"]`) |
| `run_foreground_cmd` | per host: one command line run in the foreground, blocking |
| `run_timeout` | seconds: the foreground's `timeout`, the wait's bound (320) |
| `run_wait_s` | with no foreground: seconds to wait after the launch (a timed run) |
| `run_wait_for` | with no foreground: `{prefix: "DSM-RESULT", count: N}`, polled every 2 s |
| `run_env`, `run_pin_core`, `run_rt_prio` | `env A=B …`, `taskset -c <core>`, `chrt -f <prio>` for every program of the run |
| `run_wrapper` | a command prefix between the pinning and the program, for every program of the run: the profile's `perf record -g -F 4000 -o <file> --` (`analysis/milestone/profile.sh`) |
| `run_perf_out` | the profile's data file on the host when the wrapper records one. The collect step writes two `perf report --stdio` texts on the host: the self time with its callers, and the inclusive time (`--children -g none`). It fetches them beside the result file as `<result>.<host>.perf.txt` and `<result>.<host>.perf-children.txt`. |
| `run_stat_out` | the file a `perf stat -o <file>` `run_wrapper` writes on each host (the baseline, `analysis/milestone/actions.sh`). It is fetched beside the result file as `<result>.<host>.stat.txt` after the reap: perf stat writes its counters when the program it wrapped exits. |
| `run_probes` | the CPU counters before and after, the clock-sync state (`false`) |
| `run_probe_before` | when the "before" snapshot is taken: `launch` (the whole run) or `collect` (after the launch and the play's own pause: `vr.yaml`, whose window covers the clients' load only) |
| `run_log_dir` | on each host, the directory of the background logs (`/tmp/commpass-run`). The plays of the kill cells set it in their own vars. The killer they launch beside the replica (`tools/kill_after_ready.py`, the second background command of the kill host) can then name the replica's log before the role runs. |
| `run_reap_scope` | `hosts`: the stale-kill and the reap act on `run_hosts` (several detector sessions can share an inventory). `all`: they act on every host of the play, the choice of the register plays. A stray replica of an earlier, larger run outside this run's slice answers on the wire. |
| `run_variables` | the play's variables to record, as strings |
| `run_tier` | the tier the result names: the last inventory source's stem (`inventories/<preset>.yaml` → the preset; the VM's `vm.yaml`); the matrix passes it |
| `run_caps_dir` | the capabilities probes the result's `nodes` block reads (`.matrix/<tier>/caps`) |
| `results_file` | controller path of the result file; empty = none written; a relative path is resolved against the directory `ansible-playbook` was run from |

A red play writes no file: the play's assertions come before `write`, so a
partial run ends red with no result, never with a half-empty one.

## Example: `vr.yaml`

The play computes one command line (`vr_cmd`) from the interface, the backend,
the load and the peers. It names it per host: a replica's in
`run_background_cmds`, a client's in `run_foreground_cmd`. It includes
`launch`, pauses 3 s for discovery, includes `collect` and asserts every
client's `VR-RESULT` line on `run_output.stdout`. Then come `reap` and `write`.
`just vm-play vr.yaml "-e results_file=$PWD/.matrix/vm/results/vr.json"` writes
the file; `uv --project cloudlab run commpass-cloudlab results summarize
.matrix/vm/results/vr.json --family VR-RESULT` prints the clients' table.

Tests: `cloudlab/tests/test_run_role.py` (the plays include the role and launch
nothing by hand; the entry points; the write step's directory and files).
