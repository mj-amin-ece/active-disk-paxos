#!/usr/bin/env bash
# The starvation runs of report/ (the catch-up after a backoff). Two configurations where a key stays busy run ten
# times each, then the 1024-register point at 2x64 three times as a check of regression. It prints one line per
# client with the slowest operation, the window and the counters. A stalled lane shows as a maximum of seconds, and
# as more operations in the window than the client measured.
#
# Usage: bash analysis/adp/starvation.sh <binary> <label>, from the repository root. The binary without the catch-up
# is the `nocatchup` variant that analysis/adp/ablation.sh leaves in /tmp/adp_nocatchup. report/make_tables.py does
# not read this output; the report quotes it from report/generated/local-starvation-{before,after}.txt.
set -u
binary=$1
label=$2

# summary <log>...: one line per client record of the logs.
summary() {
  python3 - "$@" <<'PY'
import sys

for path in sys.argv[1:]:
    with open(path) as log:
        for line in log:
            if not line.startswith("ADP-RESULT"):
                continue
            f = dict(word.split("=", 1) for word in line.split()[1:] if "=" in word)
            print(
                f"  {f['node']} max_us={float(f['max_us']):.0f} window_ms={float(f['window_ms']):.0f}"
                f" window_ops={f['window_ops']} ops={f['ops']} aborts={f['aborts_per_op']}"
                f" refresh={f['refreshes_per_op']} rounds={f['rounds_per_op']} thr={f['thr_ops_s']} p99={f['p99_us']}"
            )
            break
PY
}

# The contention run's configuration: 3 members, 2 clients with 8 operations in flight each on 8 registers.
peers=(s1=127.0.0.1:16601 s2=127.0.0.1:16602 s3=127.0.0.1:16603 c01=127.0.0.1:16604 c02=127.0.0.1:16605)
words=(50 8 uniform ranked 8 200000 2000 16 /tmp/starvation-dump)
for run in $(seq 1 10); do
  rm -f /tmp/starvation-c01.log /tmp/starvation-c02.log
  for port in 16601 16602 16603; do
    "$binary" lo udp member "$port" "${words[@]}" "${peers[@]}" > /dev/null 2>&1 &
  done
  "$binary" lo udp client 16604 "${words[@]}" "${peers[@]}" > /tmp/starvation-c01.log 2>&1 &
  "$binary" lo udp client 16605 "${words[@]}" "${peers[@]}" > /tmp/starvation-c02.log 2>&1 &
  for _ in $(seq 1 1200); do
    [ "$(cat /tmp/starvation-c0*.log 2> /dev/null | grep -c ADP-RESULT)" -ge 2 ] && break
    sleep 0.1
  done
  echo "$label contention run $run"
  summary /tmp/starvation-c01.log /tmp/starvation-c02.log
  # The pattern names the processes, not this script, whose command line holds the binary's path too.
  pkill -f "$binary lo udp" || true
  sleep 0.5
done

# One member, 2 clients with 64 operations in flight each on 64 registers: every key always has both clients on it.
for run in $(seq 1 10); do
  rm -rf /tmp/starvation-n1
  python3 analysis/adp/local.py "$binary" /tmp/starvation-n1 --servers 1 --workloads mixed --points 2x64 \
    --registers 64 > /dev/null 2>&1
  echo "$label n1-2x64-r64 run $run"
  summary /tmp/starvation-n1/*/c0*.log
done

# The grid's own setting, 1024 registers, as a check that the rule costs nothing where keys are rarely shared.
for run in 1 2 3; do
  rm -rf /tmp/starvation-n3
  python3 analysis/adp/local.py "$binary" /tmp/starvation-n3 --servers 3 --workloads mixed --points 2x64 > /dev/null 2>&1
  echo "$label n3-2x64-r1024 run $run"
  summary /tmp/starvation-n3/*/c0*.log
done
