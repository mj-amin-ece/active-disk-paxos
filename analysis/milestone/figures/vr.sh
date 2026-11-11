#!/usr/bin/env bash
# The VR load sweep of the paper's figure on a tier (the points of `figures.py points vr`).
# The grid is udp, afxdp, rdma by f 1, 2, 3 by load 1 to 256, with one client node and the paper's request counts.
# The nodes are stock: `just tune <tier> default` first, as the paper's untuned grid. One result file per point under
# <outdir>, resumable.
# `--only slug,slug` runs the named points alone.
# `--tree tag` runs the paper's tag deployed beside the tree (/local/commpass-paper, tag.sh) through the tag's own
# plays. The plays are under its worktree /tmp/commpass-paper, or in the ansible directory TAG_ANSIBLE_DIR names.
# Every point variable is checked against what the tag's play declares.
# `--tree before` runs the before tree of the milestones (/local/commpass-before). `--tree /local/<dir>` runs any tree
# deployed beside it. Both go through the tree's own plays, as ab.sh runs the old tree: the tree's own history on the
# hosts of today.
# Usage: vr.sh [--only <slug,slug>] [--tree tree|tag|before|/local/<dir>] <tier> <outdir>
ONLY=""; TREE=tree
while [ $# -gt 2 ]; do
  case $1 in
    --only) ONLY=$2; shift 2 ;;  # read by common.sh's only_point
    --tree) TREE=$2; shift 2 ;;
    *) echo "vr.sh: unknown option $1" >&2; exit 2 ;;
  esac
done
# shellcheck disable=SC2034  # T, OUT and POINT_EXTRA are common.sh's inputs
T=$1; OUT=$2
POINT_EXTRA=()
case $TREE in
  tree) ;;
  tag) export ANSIBLE_DIR=${TAG_ANSIBLE_DIR:-/tmp/commpass-paper/ansible}; POINT_EXTRA=(-e base_dir=/local/commpass-paper -e build_preset=release) ;;
  before) POINT_EXTRA=(-e base_dir=/local/commpass-before) ;;
  /*) POINT_EXTRA=(-e "base_dir=$TREE") ;;
  *) echo "vr.sh: --tree takes tree, tag, before or a deployed tree's path, not $TREE" >&2; exit 2 ;;
esac
# shellcheck source=analysis/milestone/figures/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
if [ "$TREE" = tag ] && [ ! -d "$ANSIBLE_DIR" ]; then echo "vr.sh: the tag's worktree is absent: run tag.sh $T first" >&2; exit 2; fi
python3 -I "$FIG/figures.py" points vr | while IFS=$'\t' read -r slug play vars _ _; do
  only_point "$slug" || continue
  if [ "$TREE" = tag ] && ! python3 -I "$FIG/figures.py" tag-check "$ANSIBLE_DIR/commpass/$play" "$vars"; then
    echo "[$(ts)] $slug: the tag's play lacks a variable of the point (undeclared): skipped" >&2
    continue
  fi
  run_point "$slug" "$play" "$vars"
done
echo "[$(ts)] vr sweep done ($TREE): $(find "$OUT" -maxdepth 1 -name "vr-*.json" | wc -l) results"
