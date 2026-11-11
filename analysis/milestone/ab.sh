#!/usr/bin/env bash
# The A/B on one hardware tier: the before tree against the current tree (/local/commpass). The before tree is
# built in /local/commpass-before; OLD_DIR overrides the directory. The two run in alternating pairs for REPS
# rounds on the gated cells:
# - the ping-pongs and VR f=1 on the three backends;
# - the registers;
# - the kernel twins of the detectors.
# Both trees must be deployed and built (tier.sh does that). Each run writes one line to <outfile>:
#   <old|new> rep=<n> cell=<name> rc=<rc> [rt_us=…|throughput_ops=… p50_us=…|detect_ms=…]
# and ab_table.py folds the file into the table. The line of a register cell carries thr_ops_s and p50_us.
# ONLY="cell cell" restricts a round to those cells. NEW_VARS='"name": "value", ...' adds play variables to the
# runs of the new tree only, for a control the old tree cannot run. NEW_VARS='"vr_flags": "--unicast"' is VR on
# the send loop against the old tree.
# Usage: ab.sh <tier> <reps> <outfile>
# The per-run transcripts go beside <outfile> under ab-logs/<tier>/.
set -u

TIER=$1
REPS=$2
OUT=$3
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
INV=$REPO/ansible/inventories/$TIER.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"

# The log directory is made absolute, because the play resolves a relative results_file under ansible/.
LOGDIR=$(realpath -m "$(dirname "$OUT")")/ab-logs/$TIER
mkdir -p "$LOGDIR"

# Runs a play of this tree against the tier's inventory.
pb() {
  (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible-playbook "$@")
}

# Kills the example programs a previous run left on the nodes.
reap() {
  (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible all -b -m shell \
    -a "pkill -f '[/]examples/' || true" >/dev/null 2>&1)
}

# The gated cells. Each is its play and the play's variables as JSON, joined by a bar.
# The register cells gate the engine: thr_ops_s and p50_us of the DSM-RESULT lines, per role (w_, r_). Their active
# nodes serve on after the result until the play's run_timeout ends them. So the cells carry a bound sized to
# 2000 ops (120 s) instead of the play's 600 s default. Five rounds take four hours per tier at the default.
# The detectors' kernel twins gate the dispatcher's chain. They run ukharon's ring on the kernel-side receive
# over UDP and AF_XDP, the last node killed three seconds in. The detection latency (detect_ms) is read from the
# run's result file by fd_latency.py.
declare -A CELLS=(
  [pingpong_auto]='pingpong.yaml|{"iterations": "1000"}'
  [pingpong_verify_udp]='pingpong.yaml|{"iterations": "2000", "backend": "udp", "verify": "true", "window": "8"}'
  [pingpong_verify_rdma]='pingpong.yaml|{"iterations": "2000", "backend": "rdma", "verify": "true", "window": "8"}'
  [pingpong_verify_window_64_afxdp]='pingpong.yaml|{"iterations": "20000", "backend": "afxdp", "verify": "true", "window": "64"}'
  [vr_f_1_udp]='vr.yaml|{"backend": "udp", "f": "1", "requests": "2000", "load": "1", "retransmit_ms": "10", "clients": "1"}'
  [vr_f_1_afxdp]='vr.yaml|{"backend": "afxdp", "f": "1", "requests": "2000", "load": "1", "retransmit_ms": "10", "clients": "1"}'
  [vr_f_1_rdma]='vr.yaml|{"backend": "rdma", "f": "1", "requests": "2000", "load": "1", "retransmit_ms": "10", "clients": "1"}'
  [registers_message_udp]='dsm.yaml|{"backend": "udp", "dsm_mode": "message", "writers": "1", "readers": "1", "ops": "2000", "node_count": "3", "run_timeout": "120"}'
  [registers_onesided_rdma]='dsm.yaml|{"backend": "rdma", "dsm_mode": "onesided", "writers": "1", "readers": "1", "ops": "2000", "node_count": "3", "run_timeout": "120"}'
  [ukharon_kernel_udp]='ukharon.yaml|{"backend": "udp", "hb_ms": "100", "check_ms": "250", "duration": "8", "node_count": "3", "kill_node": "2", "kill_after": "3", "fd_flags": "--topology ring --plane xdp --detect deadline"}'
  [ukharon_kernel_afxdp]='ukharon.yaml|{"backend": "afxdp", "hb_ms": "100", "check_ms": "250", "duration": "8", "node_count": "3", "kill_node": "2", "kill_after": "3", "fd_flags": "--topology ring --plane xdp --detect deadline"}'
)

# The cells of a round, in the order they run. ONLY replaces the list.
ORDER=(pingpong_auto pingpong_verify_udp pingpong_verify_rdma pingpong_verify_window_64_afxdp vr_f_1_udp vr_f_1_afxdp vr_f_1_rdma registers_message_udp registers_onesided_rdma ukharon_kernel_udp ukharon_kernel_afxdp)
if [[ -n "${ONLY:-}" ]]; then
  read -r -a ORDER <<< "$ONLY"
fi

# Runs one cell on one tree and appends the run's line to the outfile.
run_one() {  # <old|new> <base_dir> <cell> <rep>
  local label=$1 dir=$2 cell=$3 rep=$4

  # The play's variables: the cell's own, the tree as base_dir, and for the new tree what NEW_VARS adds.
  local play=${CELLS[$cell]%%|*}
  local vars=${CELLS[$cell]#*|}
  vars=${vars%\}}", \"base_dir\": \"$dir\"}"
  if [[ $label == new && -n "${NEW_VARS:-}" ]]; then
    vars=${vars%\}}", $NEW_VARS}"
  fi

  # The run's transcript and result file. A detector cell's play writes the result file, so a stale one is removed.
  local log=$LOGDIR/$cell.$label.$rep.log
  local json=$LOGDIR/$cell.$label.$rep.json
  if [[ $play == ukharon.yaml ]]; then
    rm -f "$json"
    vars=${vars%\}}", \"results_file\": \"$json\"}"
  fi

  reap
  pb "commpass/$play" -e "$vars" > "$log" 2>&1
  local rc=$?

  local nums
  # The ping-pong round trip, VR's throughput and p50, and the register cells' thr_ops_s and p50_us per role.
  # The writer's line and the reader's are two workloads, so the two lines of a run must not fold into one
  # series. The play's YAML output wraps the line, so the wrapped line is joined first. The record line is
  # key=value words up to the two fields. A bracket "not newline" is not portable: GNU grep reads [^\n] as
  # "neither backslash nor n".
  nums=$(tr -d '\000' < "$log" | sed -E ':a;N;$!ba;s/\n {8,}/ /g' | grep -aoE 'Avg round-trip: [0-9.]+|throughput_ops=[0-9.]+|p50_us=[0-9.]+|DSM-RESULT role=[wr]( [a-z_0-9]+=[^ ]+)* thr_ops_s=[0-9.]+ p50_us=[0-9.]+' | head -4 | sed -E 's/Avg round-trip: /rt_us=/; s/DSM-RESULT role=([wr]) .*thr_ops_s=([0-9.]+) p50_us=([0-9.]+)/\1_thr_ops_s=\2 \1_p50_us=\3/' | tr '\n' ' ')
  # A detector cell's number is not on the transcript: the run's result file carries the records of every node.
  if [[ $play == ukharon.yaml && -f $json ]]; then
    nums="$nums $(python3 "$REPO/analysis/milestone/fd_latency.py" "$json" 2>> "$log")"
  fi

  echo "$label rep=$rep cell=$cell rc=$rc $nums" | tee -a "$OUT"
}

# The rounds. The old tree runs first in an odd round and second in an even one.
for rep in $(seq 1 "$REPS"); do
  if (( rep % 2 )); then
    first=old
  else
    first=new
  fi

  for cell in "${ORDER[@]}"; do
    if [[ $first == old ]]; then
      run_one old "${OLD_DIR:-/local/commpass-before}" "$cell" "$rep"
      run_one new /local/commpass "$cell" "$rep"
    else
      run_one new /local/commpass "$cell" "$rep"
      run_one old "${OLD_DIR:-/local/commpass-before}" "$cell" "$rep"
    fi
  done
done

echo "done" >> "$OUT"
