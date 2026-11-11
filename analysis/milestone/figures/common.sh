# shellcheck shell=bash
# Shared by the figures' scripts: the tier's inventory, the ansible-playbook wrapper and the resumable run of one
# campaign point. Sourced, not run. Needs T (the tier) and OUT (the results directory).
set -u
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
FIG=$REPO/analysis/milestone/figures
INV=$REPO/ansible/inventories/$T.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
mkdir -p "$OUT/logs"
# ANSIBLE_DIR: the plays run (the tree's; the tag's worktree for --tree tag); POINT_EXTRA: words added to every run.
ANSIBLE_DIR=${ANSIBLE_DIR:-$REPO/ansible}
# only_point <slug>: whether ONLY names the point. ONLY is a comma-separated list of slugs, and empty it names every
# point. The rows over the bound get their second pass, and the tag beside the tree, at their points alone.
only_point() { [ -z "${ONLY:-}" ] && return 0; case ",$ONLY," in *",$1,"*) return 0 ;; *) return 1 ;; esac; }
pb() { (cd "$ANSIBLE_DIR" && ANSIBLE_INVENTORY=$INV uv --project "$REPO/cloudlab" run ansible-playbook "$@"); }
ts() { date +%H:%M:%S; }
# run_point <slug> <play> <vars-json> [extra -e words...]: the play with the point's variables and its result file.
# The point is skipped when the result file is there with its play's record (figures.py complete). A rerun after a
# failure continues where it stopped. A file left without its record, by a run killed under a deploy, is run again.
run_point() {
  local slug=$1 play=$2 vars=$3; shift 3
  if python3 -I "$FIG/figures.py" complete "$OUT/$slug.json" 2>/dev/null; then echo "[$(ts)] $slug: done already"; return 0; fi
  # FIGURES_DRY_RUN set: the point printed in place of the play (the scripts' tests read the points a run would make).
  if [ -n "${FIGURES_DRY_RUN:-}" ]; then echo "[$(ts)] [dry] $slug $play $vars ${POINT_EXTRA[*]+${POINT_EXTRA[*]}} $*"; return 0; fi
  echo "[$(ts)] $slug ..."
  pb "commpass/$play" -e "$vars" -e "results_file=$OUT/$slug.json" ${POINT_EXTRA[@]+"${POINT_EXTRA[@]}"} "$@" > "$OUT/logs/$slug.log" 2>&1
  local rc=$?
  if python3 -I "$FIG/figures.py" complete "$OUT/$slug.json" 2>/dev/null; then echo "[$(ts)] $slug: ok (rc=$rc)"; else echo "[$(ts)] $slug: NO RESULT (rc=$rc), see logs/$slug.log"; fi
  return 0
}
