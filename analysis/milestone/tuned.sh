#!/usr/bin/env bash
# The paper's tuned detectors through the library: the probe cell (`ukharon_fp`, the ring, the send plane,
# the freeze detector) on three shielded nodes of a hardware tier. The configuration does what the paper's
# provisioning did by hand: HIGH_PERFORMANCE, the boot-isolated cores required, queue 0 of the data NIC, the high
# power level. The cell runs at a 10 µs heartbeat over the thresholds X_US, on each backend, RUN_S seconds per
# point. The FD-FP-SUMMARY line of every node is fetched after each run. The output is one row per
# (backend, x_us, node): `backend x_us node fp elapsed_s fp_per_min` plus `fp_per_min_per_link`. The ring probe has
# one link per monitor, so the per-link column repeats the per-minute one. Per link is the unit of the paper's
# data (the results_ukfp_tuned.csv of its detector campaign).
# The shield and the tune play are the caller's: `just shield <tier> 2-19 "--limit node1,node2,node3"`,
# `just tune <tier> tuned "--limit node1,node2,node3"`, and their stock/default afterwards. This script runs the
# points only.
# Usage: tuned.sh <tier> <outfile>
# The defaults: X_US="50 100 200 1000" BACKENDS="udp afxdp rdma" RUN_S=60.
set -u
T=$1; OUT=$2
X_US=${X_US:-"50 100 200 1000"}
BACKENDS=${BACKENDS:-"udp afxdp rdma"}
RUN_S=${RUN_S:-60}
HB_US=${HB_US:-10}
BASE_DIR=${BASE_DIR:-/local/commpass}   # the tree on the nodes: /local/commpass-before for the milestone's before tree
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
INV=$REPO/ansible/inventories/$T.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
LOG=/tmp/commpass-run/fd-0.log
pb() { (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible-playbook "$@"); }
fetch() {  # the summary line from each of the three nodes: "node: FD-FP-SUMMARY ..."
  (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible node1,node2,node3 -m shell -a "echo \$(hostname -s): \$(grep -a FD-FP-SUMMARY $LOG | tail -1)" 2>/dev/null | grep -a "FD-FP-SUMMARY")
}
echo "# tuned probe on $T: hb_us=$HB_US run_s=$RUN_S; backend x_us node fp elapsed_s fp_per_min fp_per_min_per_link" > "$OUT"
for backend in $BACKENDS; do
  for x in $X_US; do
    (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible node1,node2,node3 -b -m shell -a "pkill -f '[/]examples/' || true" >/dev/null 2>&1)
    VARS="{\"backend\": \"$backend\", \"hb_us\": \"$HB_US\", \"x_us\": \"$x\", \"run_s\": \"$RUN_S\", \"fp_node_count\": \"3\", \"fd_isolation\": \"high\", \"fd_kernel_cores\": \"require\", \"fd_queues\": \"0\", \"fd_power\": \"high\", \"fd_flags\": \"--topology ring --plane send --detect freeze --probe\", \"base_dir\": \"$BASE_DIR\"}"
    pb commpass/ukharon_fp.yaml -e "$VARS" > "$(dirname "$OUT")/tuned-$T.$backend.$x.log" 2>&1
    rc=$?
    fetch | while read -r line; do
      node=${line%%:*}
      fp=$(sed -nE 's/.* fp=([0-9]+).*/\1/p' <<< "$line"); el=$(sed -nE 's/.* elapsed_s=([0-9]+).*/\1/p' <<< "$line"); pm=$(sed -nE 's/.* fp_per_min=([0-9.e+-]+).*/\1/p' <<< "$line")
      echo "$backend $x $node ${fp:-?} ${el:-?} ${pm:-?} ${pm:-?} rc=$rc"
    done | tee -a "$OUT"
  done
done
echo "done" >> "$OUT"
