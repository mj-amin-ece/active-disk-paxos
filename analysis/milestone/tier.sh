#!/usr/bin/env bash
# The milestone of one hardware tier, in order:
# - clean the nodes, deploy and build this tree;
# - the scenario matrix, then the unit tests under asan;
# - the tier's matrix compared with its copy taken before the run, or with the one committed at <before-ref>
#   when no copy exists. It runs `just compare … --force`: the milestone's record checks the node states, not
#   the tool;
# - the before tree beside the new one: a worktree of <before-ref> at /tmp/commpass-before, deployed and built
#   into /local/commpass-before;
# - the A/B (ab.sh, five rounds unless AB_ROUNDS says otherwise) and its table (ab_table.py).
# Every log goes under <workspace-dir>; the step lines and the table to <workspace-dir>/tier-<preset>.log.
# Usage: tier.sh <preset> <before-ref> <workspace-dir> [<old-label> <new-label>]
# An empty label takes the default: "before (<before-ref>)" and "after (<HEAD>)".
set -u
p=$1; BEFORE=$2; OLD_LABEL=${4:-}; NEW_LABEL=${5:-}
W=$(realpath -m "$3")  # absolute before the cd below: a relative workspace is the caller's, not the repository's
R=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
INV=$R/ansible/inventories/$p.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
[[ -n $OLD_LABEL ]] || OLD_LABEL="before ($BEFORE)"
[[ -n $NEW_LABEL ]] || NEW_LABEL="after ($(git -C "$R" rev-parse --short HEAD))"
BEFORE_TREE=/tmp/commpass-before
# The matrix file of the tier as it is before this run. The matrix files are not committed by
# default, so a before-ref may carry none to show; the comparison then reads this copy.
BEFORE_MATRIX=$W/before-matrix-$p.md
mkdir -p "$W"; LOG=$W/tier-$p.log
cd "$R" || exit 1
step() { echo "== $(date +%H:%M:%S) $*" | tee -a "$LOG"; }
ansible_all() { (cd "$R/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible all -b -m shell -a "$1"); }
play() { (cd "$1/ansible" && ANSIBLE_INVENTORY=$INV uv --project "$R/cloudlab" run ansible-playbook "${@:2}"); }

mkdir -p "$W"; cp "$R/${COMMPASS_BASELINES:-.matrix/baselines}/$p.md" "$BEFORE_MATRIX" 2>/dev/null || true
step clean
ansible_all "rm -rf /local/commpass/build/release /local/commpass/build/asan /local/commpass-before; pkill -f '[/]examples/' || true" >> "$LOG" 2>&1
step deploy
just deploy "$p" > "$W/deploy-$p.log" 2>&1; echo "deploy exit=$?" | tee -a "$LOG"
step build
just build "$p" > "$W/build-$p.log" 2>&1; echo "build exit=$?" | tee -a "$LOG"
step matrix
just matrix "$p" > "$W/matrix-$p.log" 2>&1; echo "matrix exit=$?: $(tail -1 "$W/matrix-$p.log")" | tee -a "$LOG"
step asan
(play "$R" commpass/build.yaml -e build_preset=asan && play "$R" commpass/unit_tests.yaml -e build_preset=asan) > "$W/asan-$p.log" 2>&1
echo "asan exit=$?: $(grep -a 'tests passed' "$W/asan-$p.log" | tail -1 | sed 's/^ *//' | cut -c1-70)" | tee -a "$LOG"
step compare
# The copy taken before the run first: the record is untracked, so the matrix on disk is the one the previous
# milestone ended with. A before-ref from before the record left the tree carries the matrix of some earlier run.
if [[ -s $BEFORE_MATRIX ]]; then
  just compare "$p" "$BEFORE_MATRIX" "--force" > "$W/compare-$p.log" 2>&1
else
  just compare "$p" "$BEFORE" "--force" > "$W/compare-$p.log" 2>&1  # no page on disk: the ref's
fi
echo "compare exit=$?: $(grep -aE 'identical|changed|slower|faster|differ' "$W/compare-$p.log" | head -3 | tr '\n' ' ')" | tee -a "$LOG"
step before-tree
git -C "$R" worktree prune
if [[ -e $BEFORE_TREE/.git ]]; then
  git -C "$BEFORE_TREE" checkout --quiet --detach "$BEFORE"
else
  rm -rf "$BEFORE_TREE"  # a leftover that is no worktree of this repository (the registration was pruned)
  git -C "$R" worktree add --quiet --detach "$BEFORE_TREE" "$BEFORE"
fi
want=$(git -C "$R" rev-parse --verify "$BEFORE^{commit}"); have=$(git -C "$BEFORE_TREE" rev-parse HEAD)
if [[ $have != "$want" ]]; then
  echo "before tree at $BEFORE_TREE is at $have, is not at $BEFORE ($want): refusing to measure against it" | tee -a "$LOG"
  exit 1
fi
echo "before tree: $(git -C "$BEFORE_TREE" rev-parse --short HEAD) at $BEFORE_TREE" | tee -a "$LOG"
(play "$BEFORE_TREE" commpass/deploy.yaml -e base_dir=/local/commpass-before && play "$BEFORE_TREE" commpass/build.yaml -e base_dir=/local/commpass-before) > "$W/before-$p.log" 2>&1
echo "before exit=$?" | tee -a "$LOG"
step ab
# AB_ROUNDS: the rounds of the A/B (five by default, the xl170 count; the r320 takes ten).
"$R/analysis/milestone/ab.sh" "$p" "${AB_ROUNDS:-5}" "$W/ab-$p.txt" > "$W/ab-$p.run.log" 2>&1; echo "ab exit=$? (${AB_ROUNDS:-5} rounds)" | tee -a "$LOG"
python3 "$R/analysis/milestone/ab_table.py" "$W/ab-$p.txt" "$p" "$OLD_LABEL" "$NEW_LABEL" | tee -a "$LOG"
step 'done'
