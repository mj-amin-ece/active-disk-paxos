#!/usr/bin/env bash
# The profile of one node-sweep point. The point's play runs in the background, and `perf record` attaches to
# the active nodes' programs once they are up, for PROFILE_RECORD seconds inside the load. It works the same
# way on two trees:
# - the tree, in its `profile` build: the release flags with the symbols and the frame pointers;
# - the paper's tag deployed beside it in /local/commpass-paper: its own plays from the worktree
#   /tmp/commpass-paper, the symbol table of its release binary.
# Two `perf report` texts per host are fetched beside the result file:
# - <slug>.<tree>.<host>.perf.txt: the self time with its callers;
# - <slug>.<tree>.<host>.perf-children.txt: the inclusive time per symbol.
# The window is the load alone. The point's operation count is raised (PROFILE_OPS, 3 000 000) so every role
# is still loading when the record ends. The play's timeout is lowered (PROFILE_TIMEOUT, 60 s). A role whose
# load outlasts the timeout prints no result, which the profile does not need.
# The run role's `run_wrapper` is the other way to record: the whole program, init and the serving-on included.
# `--figure vr` profiles a VR point instead (figures.py points vr). The program is `vr`, the hosts are the first
# replica (the primary) and the first client node, and the request count is the campaign's. That profile
# shows the tail at one to eight outstanding: the client's wait and the primary's serve against the tag.
# Usage: profile.sh [--dry-run] [--figure dsm|vr] <tier> <point-slug> <tree|tag> <outdir>
# The slugs: figures.py points <figure>.
set -u
DRY=0; FIGURE=dsm
while [[ ${1:-} == --* ]]; do
  case $1 in
    --dry-run) DRY=1; shift ;;
    --figure) FIGURE=$2; shift 2 ;;
    *) echo "profile.sh: unknown option $1" >&2; exit 2 ;;
  esac
done
case $FIGURE in dsm | vr) ;; *) echo "profile.sh: --figure takes dsm or vr, not $FIGURE" >&2; exit 2 ;; esac
if [ $# -ne 4 ]; then echo "usage: profile.sh [--dry-run] [--figure dsm|vr] <tier> <point-slug> <tree|tag> <outdir>" >&2; exit 2; fi
# The outdir absolute: the plays and the fetches run from other directories.
T=$1; SLUG=$2; TREE=$3; OUT=$(realpath -m "$4")
case $TREE in
  tree | tag) ;;
  *) echo "profile.sh: '$TREE' names no tree: tree or tag" >&2; exit 2 ;;
esac
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
FIG=$REPO/analysis/milestone/figures
INV=$REPO/ansible/inventories/$T.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
PROFILE_OPS=${PROFILE_OPS:-3000000}
PROFILE_TIMEOUT=${PROFILE_TIMEOUT:-60}
PROFILE_RECORD=${PROFILE_RECORD:-8}
PERF_OUT=/tmp/commpass-run/perf.data
TAG_TREE=/tmp/commpass-paper
line=$(python3 -I "$FIG/figures.py" points "$FIGURE" | awk -F'\t' -v s="$SLUG" '$1 == s')
if [ -z "$line" ]; then echo "profile.sh: unknown point '$SLUG' (figures.py points $FIGURE names them)" >&2; exit 2; fi
play=$(cut -f2 <<< "$line")
if [ "$FIGURE" = dsm ]; then
  PROGRAM=abd
  vars=$(python3 -c 'import json, sys; v = json.loads(sys.argv[1]); v["ops"] = sys.argv[2]; v["run_timeout"] = sys.argv[3]; print(json.dumps(v))' "$(cut -f3 <<< "$line")" "$PROFILE_OPS" "$PROFILE_TIMEOUT")
else
  PROGRAM=vr
  # The campaign's requests (a million over RDMA): the load outlasts the record.
  vars=$(cut -f3 <<< "$line")
fi
# The extra variables as JSON: a `-e key=value` with spaces in the value is split by ansible at the spaces.
if [ "$TREE" = tree ]; then
  ANSIBLE_DIR=$REPO/ansible
  EXTRA=(-e '{"build_preset": "profile"}')
else
  ANSIBLE_DIR=$TAG_TREE/ansible
  EXTRA=(-e '{"build_preset": "release", "base_dir": "/local/commpass-paper"}')
fi
CMD=(ansible-playbook "commpass/$play" -e "$vars" "${EXTRA[@]}" -e "results_file=$OUT/$SLUG.$TREE.json")
# The hosts profiled. For a register point, the active nodes: the sorted inventory's first node_count hosts, and
# among them the first writers + readers, the slice the play takes. For a VR point, the primary (the first
# replica) and the first client node (after the 2f+1 replicas).
active_hosts() {
  (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible-inventory --list 2>/dev/null) | python3 -c '
import json, re, sys
inv = json.load(sys.stdin); v = json.loads(sys.argv[1]); figure = sys.argv[2]
hosts = sorted(inv["_meta"]["hostvars"], key=lambda h: [int(t) if t.isdigit() else t for t in re.split(r"(\d+)", h)])
if figure == "vr":
    replicas = 2 * int(v["f"]) + 1
    print(",".join([hosts[0], hosts[replicas]]))
else:
    n = int(v["node_count"]) or len(hosts); hosts = hosts[:n]
    print(",".join(hosts[: int(v["writers"]) + int(v["readers"])]))' "$vars" "$FIGURE"
}
RECORD="mkdir -p $(dirname $PERF_OUT); perf record -g -F 4000 -p \$(pgrep -x $PROGRAM | head -1) -o $PERF_OUT -- sleep $PROFILE_RECORD > /dev/null 2>&1; perf report --stdio --no-children --percent-limit 0.5 -i $PERF_OUT > $PERF_OUT.txt 2>&1; perf report --stdio --children -g none --percent-limit 0.5 -i $PERF_OUT > $PERF_OUT.children.txt 2>&1"
if [ $DRY = 1 ]; then
  echo "cd $ANSIBLE_DIR && ANSIBLE_INVENTORY=$INV uv --project $REPO/cloudlab run ${CMD[*]}"
  echo "then, on the hosts profiled ($([ "$FIGURE" = vr ] && echo 'the primary and the client' || echo 'the active nodes')) once $PROGRAM is up: $RECORD; the two reports fetched to $OUT/$SLUG.$TREE.<host>.perf.txt and .perf-children.txt"
  exit 0
fi
if [ "$TREE" = tag ] && [ ! -d "$TAG_TREE/ansible" ]; then echo "profile.sh: the tag's worktree $TAG_TREE is absent: run tag.sh $T first" >&2; exit 2; fi
if [ "$TREE" = tag ] && ! python3 -I "$FIG/figures.py" tag-check "$ANSIBLE_DIR/commpass/$play" "$vars"; then echo "profile.sh: the tag's play lacks a variable of the point" >&2; exit 2; fi
mkdir -p "$OUT/logs"
ad_hoc() { (cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible "$@"); }
hosts=$(active_hosts "$vars")
if [ "$TREE" = tree ]; then
  # The profile build is refreshed only by a build with build_preset=profile. A binary older than the sources of
  # the tree on the first host profiled would measure another tree, so it is refused by name.
  first=${hosts%%,*}
  stale=$(ad_hoc "$first" -m shell -a "cd /local/commpass && find include src examples -name '*.cpp' -newer build/profile/examples/$PROGRAM -o -name '*.h' -newer build/profile/examples/$PROGRAM 2>/dev/null | head -1; test -x build/profile/examples/$PROGRAM || echo 'no profile binary'" 2>/dev/null | grep -vE "^$first \|" | head -1)
  if [ -n "$stale" ]; then
    echo "profile.sh: the profile binary of $PROGRAM on $first is older than the tree's sources ($stale): just build $T \"-e build_preset=profile\" first" >&2
    exit 3
  fi
fi
(cd "$ANSIBLE_DIR" && ANSIBLE_INVENTORY=$INV uv --project "$REPO/cloudlab" run "${CMD[@]}") > "$OUT/logs/$SLUG.$TREE.log" 2>&1 &
play_pid=$!
# Attach once the active programs are up (their init is a second or two), for the load's span.
for _ in $(seq 1 40); do
  if ad_hoc "$hosts" -b -m shell -a "pgrep -x $PROGRAM > /dev/null" > /dev/null 2>&1; then break; fi
  sleep 1
done
sleep 2
ad_hoc "$hosts" -b -m shell -a "$RECORD" > "$OUT/logs/$SLUG.$TREE.perf.log" 2>&1
wait $play_pid; play_rc=$?
for h in ${hosts//,/ }; do
  ad_hoc "$h" -b -m fetch -a "src=$PERF_OUT.txt dest=$OUT/$SLUG.$TREE.$h.perf.txt flat=yes" > /dev/null 2>&1
  ad_hoc "$h" -b -m fetch -a "src=$PERF_OUT.children.txt dest=$OUT/$SLUG.$TREE.$h.perf-children.txt flat=yes" > /dev/null 2>&1
done
# A report that is perf's error text does not count.
reports=$(grep -lE "^# Samples:" "$OUT/$SLUG.$TREE".*.perf.txt 2>/dev/null | wc -l)
echo "profile.sh: $SLUG on the $TREE: $reports profiles (the play's rc $play_rc)"
if [ "$play_rc" -ne 0 ] || [ "$reports" -eq 0 ]; then exit 1; fi
