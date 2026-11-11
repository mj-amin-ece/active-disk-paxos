#!/usr/bin/env bash
# The whole milestone on one hardware tier, in order:
# - tier.sh: clean, deploy, build, the matrix, asan, the comparison with <before-ref>, the before tree
#   beside the new one, the A/B and its table;
# - fp.sh: six rounds of the probe cell on both trees.
# Every log goes under <workspace-dir>; the step lines to <workspace-dir>/tier-<preset>.log. FP_OLD_LOG names the
# probe log of a before tree older than the commpass_run role (fp.sh --old-log).
# Usage: milestone.sh <preset> <before-ref> <workspace-dir> [<old-label> <new-label>]
set -u
p=$1; W=$3
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
mkdir -p "$W"; LOG=$W/tier-$p.log
"$HERE/tier.sh" "$@"
echo "== $(date +%H:%M:%S) fp" | tee -a "$LOG"
"$HERE/fp.sh" "$p" 6 "$W/fp-$p.txt" ${FP_OLD_LOG:+--old-log "$FP_OLD_LOG"} > "$W/fp-$p.run.log" 2>&1; echo "fp exit=$?" | tee -a "$LOG"
echo "== $(date +%H:%M:%S) milestone done" | tee -a "$LOG"
