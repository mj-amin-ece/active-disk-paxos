#!/usr/bin/env bash
# The probe's line (the FD-FP-SUMMARY of `ukharon_fp, isolation high [udp]`) on one hardware
# tier, both trees (the new one in /local/commpass, the before one in /local/commpass-before),
# REPS runs each in alternating order. The play keeps the logs of the probes on the nodes, in
# /tmp/commpass-run/fd-0.log of the commpass_run role, and every probe cell overwrites them. So the
# line is fetched from node1 and node2 right after each run. A before tree older than the role
# wrote /tmp/ukharon-fp.log: name it with --old-log.
# Usage: fp.sh <tier> <reps> <outfile> [--old-log <path>]
# The transcript of each run goes beside <outfile>.
set -u
T=$1; REPS=$2; OUT=$3; shift 3
OLD_LOG=/tmp/commpass-run/fd-0.log
NEW_LOG=/tmp/commpass-run/fd-0.log
while [[ $# -gt 0 ]]; do
  case $1 in
    --old-log) OLD_LOG=$2; shift 2 ;;
    *) echo "fp.sh: unknown argument $1" >&2; exit 2 ;;
  esac
done
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
INV=$REPO/ansible/inventories/$T.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
VARS='{"backend": "udp", "hb_us": "1000", "x_us": "5000", "run_s": "5", "fd_isolation": "high", "fd_flags": "--topology ring --plane send --detect freeze --probe"'
pb() { (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible-playbook "$@"); }
fetch() { (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible node1,node2 -m shell -a "grep -a FD-FP-SUMMARY $1 | tail -1" 2>/dev/null | grep -a "FD-FP-SUMMARY" | sed 's/^ *//'); }
run_one() {  # <old|new> <base_dir> <rep>
  local label=$1 dir=$2 rep=$3
  (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible all -b -m shell -a "pkill -f '[/]examples/' || true" >/dev/null 2>&1)
  pb commpass/ukharon_fp.yaml -e "$VARS, \"base_dir\": \"$dir\"}" > "$(dirname "$OUT")/fp-$T.$label.$rep.log" 2>&1
  local rc=$?
  local log=$OLD_LOG; [[ $label == new ]] && log=$NEW_LOG
  echo "$label rep=$rep rc=$rc $(fetch "$log" | tr '\n' ' ')" | tee -a "$OUT"
}
for rep in $(seq 1 "$REPS"); do
  if (( rep % 2 )); then
    run_one old /local/commpass-before "$rep"; run_one new /local/commpass "$rep"
  else
    run_one new /local/commpass "$rep"; run_one old /local/commpass-before "$rep"
  fi
done
echo "done" >> "$OUT"
