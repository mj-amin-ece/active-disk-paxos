#!/usr/bin/env bash
# The baseline (issue #12): what the host spends per frame today, for an offload follow-up to compare against.
# On a tier it runs:
# - the primitives play of every backend (examples/primitives) at each power level;
# - the register cells at three nodes: the message plane on every backend, the one-sided plane on RDMA.
# The primitives are send, send with eight in flight, ack, quorum, the kernel-side twins where the responders
# offload, and the one-sided read / write / cas on RDMA.
# Each run is under `perf stat -e cycles,instructions,task-clock` on every program of the run. The result files and
# the stat outputs land in <outdir>, and actions_table.py renders the table of the page from them.
#
# Usage: actions.sh [--dry-run] <tier> <outdir>.
#
# The window of the counters is the whole run: the discovery, the load, the moments before the reap. The plays end
# on their result lines, so the load is most of it; the page says so. The register cells take the default
# run_timeout the tree gives the point as the bound on a stall.
set -euo pipefail
dry=false
if [ "${1:-}" = "--dry-run" ]; then dry=true; shift; fi
if [ $# -ne 2 ]; then echo "usage: actions.sh [--dry-run] <tier> <outdir>" >&2; exit 2; fi
tier=$1
outdir=$2
case "$outdir" in /*) ;; *) outdir="$PWD/$outdir" ;; esac
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
inventory="$root/ansible/inventories/$tier.yaml"
wrapper="perf stat -e cycles,instructions,task-clock -o /tmp/commpass-run/stat.txt --"
PRIM_OPS=${PRIM_OPS:-10000}
DSM_OPS=${DSM_OPS:-20000}

run_play() { # run_play <play> <json vars> <results file>
  local play=$1 vars=$2 results=$3
  local common
  common=$(printf '{"run_wrapper": "%s", "run_stat_out": "/tmp/commpass-run/stat.txt"}' "$wrapper")
  if $dry; then
    echo "ansible-playbook commpass/$play -e '$vars' -e '$common' -e results_file=$results"
    return 0
  fi
  mkdir -p "$outdir"
  (cd "$root/ansible" && ANSIBLE_INVENTORY="$inventory" uv --project "$root/cloudlab" run ansible-playbook "commpass/$play" -e "$vars" -e "$common" -e "results_file=$results" > "$results.log" 2>&1) \
    || echo "actions: $play failed for $results (see $results.log)" >&2
}

for backend in udp afxdp rdma; do
  for power in high balanced low; do
    run_play primitives.yaml "{\"backend\": \"$backend\", \"ops\": \"$PRIM_OPS\", \"power\": \"$power\"}" "$outdir/primitives-$backend-$power.json"
  done
done
for backend in udp afxdp rdma; do
  run_play dsm.yaml "{\"backend\": \"$backend\", \"dsm_mode\": \"message\", \"node_count\": \"3\", \"writers\": \"1\", \"readers\": \"1\", \"ops\": \"$DSM_OPS\"}" "$outdir/registers-$backend-message.json"
done
run_play dsm.yaml "{\"backend\": \"rdma\", \"dsm_mode\": \"onesided\", \"node_count\": \"3\", \"writers\": \"1\", \"readers\": \"1\", \"ops\": \"$DSM_OPS\"}" "$outdir/registers-rdma-onesided.json"
if ! $dry; then
  python3 "$root/analysis/milestone/actions_table.py" "$outdir" > "$outdir/table.md"
  echo "actions: the table is $outdir/table.md"
fi
