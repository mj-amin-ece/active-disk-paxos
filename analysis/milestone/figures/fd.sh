#!/usr/bin/env bash
# The detectors' threshold sweep of the paper's figure on a tier (the points of `figures.py points fd`).
# It runs ukharon_fp on udp, afxdp, rdma and fide_mcast_fp on rdma at a 10 µs heartbeat over thirteen thresholds, 60 s
# each. The first wave's three sessions run on nodes 1-3, 4-6 and 7-9 at once, the second wave alone.
# The <state> argument is stock (the nodes as they are, isolation none) or tuned. The tuned state needs
# `just shield <tier> 2-19` and `just tune <tier> tuned` on all nine nodes first. The configuration then asks for
# HIGH_PERFORMANCE, the boot-isolated cores required, queue 0 and the high power level.
# One result file per point under <outdir>, resumable. `--only slug,slug` runs the named points alone: a second pass
# of the rows over the bound.
# Usage: fd.sh [--only <slug,slug>] <tier> <outdir> <stock|tuned>
ONLY=""
while [ $# -gt 3 ]; do
  case $1 in
    --only) ONLY=$2; shift 2 ;;  # read by common.sh's only_point
    *) echo "fd.sh: unknown option $1" >&2; exit 2 ;;
  esac
done
# shellcheck disable=SC2034  # T and OUT are common.sh's inputs
T=$1; OUT=$2; STATE=${3:-stock}
# shellcheck source=analysis/milestone/figures/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
case $STATE in
  stock) STATE_VARS=(-e fd_isolation=none) ;;
  tuned) STATE_VARS=(-e fd_isolation=high -e fd_kernel_cores=require -e fd_queues=0 -e fd_power=high) ;;
  *) echo "state must be stock or tuned (got $STATE)"; exit 2 ;;
esac
cur_x=""; cur_wave=""
while IFS=$'\t' read -r slug play vars x wave; do
  only_point "$slug" || continue
  if [ "$x/$wave" != "$cur_x/$cur_wave" ]; then wait; cur_x=$x; cur_wave=$wave; fi
  run_point "$slug" "$play" "$vars" "${STATE_VARS[@]}" &
done < <(python3 -I "$FIG/figures.py" points fd)
wait
echo "[$(ts)] fd sweep ($STATE) done: $(find "$OUT" -maxdepth 1 -name "fd-*.json" | wc -l) results"
