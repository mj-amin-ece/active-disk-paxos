#!/usr/bin/env bash
# The registers' figures on a tier (the points of `figures.py points registers` and `points dsm`).
# First the head-to-head (abd_ycsb.yaml): three servers, sixteen client processes on four hosts, one register,
# workloads A and B. Its RDMA series run over IPoIB as the paper's, so `just rdma <tier>` comes first. Every client's
# latency dump is fetched beside its result file.
# Then the message-plane node sweep (dsm.yaml): n 3, 5, 7, 9 and the writers by readers grid at 9.
# One result file per point under <outdir>, resumable.
# `--series a,b` runs the named series of the node sweep alone, without the head-to-head.
# `--tree tag` runs the paper's tag deployed beside the tree (/local/commpass-paper, tag.sh) through the tag's own
# plays (its worktree /tmp/commpass-paper). Every point variable is checked against what the tag's play declares.
# `--ipoib` runs the sweep's points over the IPoIB plane (the play's `use_ipoib=true`), as the RDMA series of the
# head-to-head: `just rdma <tier>` first. That is the InfiniBand fabric by name, where the cluster LAN's own port is
# RoCE (the r320's ConnectX-3 VPI card). Which fabric the sweep compares on is the page's business.
# `--tree before` runs the before tree of the milestones (/local/commpass-before, the old tree of the A/B) through the
# tree's own plays, as ab.sh does. It gives a sweep series on the two trees when the figure's rows against the
# previous close are over the bound on the same hosts.
# Usage: registers.sh [--series <s,s>] [--tree tree|tag|before] [--ipoib] <tier> <outdir>
SERIES=""; TREE=tree; IPOIB=0
while [ $# -gt 2 ]; do
  case $1 in
    --series) SERIES=$2; shift 2 ;;
    --tree) TREE=$2; shift 2 ;;
    --ipoib) IPOIB=1; shift ;;
    *) echo "registers.sh: unknown option $1" >&2; exit 2 ;;
  esac
done
# shellcheck disable=SC2034  # T, OUT and POINT_EXTRA are common.sh's inputs
T=$1; OUT=$2
POINT_EXTRA=()
case $TREE in
  tree) ;;
  tag) export ANSIBLE_DIR=/tmp/commpass-paper/ansible; POINT_EXTRA=(-e base_dir=/local/commpass-paper -e build_preset=release) ;;
  before) POINT_EXTRA=(-e base_dir=/local/commpass-before) ;;
  *) echo "registers.sh: --tree takes tree, tag or before, not $TREE" >&2; exit 2 ;;
esac
if [ $IPOIB = 1 ]; then POINT_EXTRA+=(-e use_ipoib=true); fi
# shellcheck source=analysis/milestone/figures/common.sh
source "$(dirname "${BASH_SOURCE[0]}")/common.sh"
if [ "$TREE" = tag ] && [ ! -d "$ANSIBLE_DIR" ]; then echo "registers.sh: the tag's worktree is absent: run tag.sh $T first" >&2; exit 2; fi
if [ $IPOIB = 1 ] && [ "$TREE" = tag ]; then
  # The tag's play fixes its IPoIB subnet (10.10.99) in its own vars, above the inventory's. The subnet of the tier is
  # passed in instead. It is read off the first node's IPoIB address (what `just rdma` gave it), not the inventory's
  # expression.
  subnet=$(cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible node1 -m shell -a "ip -br addr show ibp8s0 | awk '{print \$3}' | cut -d/ -f1 | cut -d. -f1-3" 2>/dev/null | grep -E '^[0-9]+\.[0-9]+\.[0-9]+$' | head -1)
  if [ -z "$subnet" ]; then echo "registers.sh: the tier's IPoIB subnet could not be read off node1's ibp8s0" >&2; exit 2; fi
  POINT_EXTRA+=(-e "ipoib_subnet=$subnet")
fi
if [ -z "$SERIES" ]; then
  python3 -I "$FIG/figures.py" points registers | while IFS=$'\t' read -r slug play vars _ _; do
    run_point "$slug" "$play" "$vars" -e "results_dir=$OUT/$slug.dumps"
  done
fi
python3 -I "$FIG/figures.py" points dsm | while IFS=$'\t' read -r slug play vars _ _; do
  if [ -n "$SERIES" ]; then
    series=${slug#dsm-}; series=${series%%-n*}
    case ",$SERIES," in *",$series,"*) ;; *) continue ;; esac
  fi
  if [ "$TREE" = tag ] && ! python3 -I "$FIG/figures.py" tag-check "$ANSIBLE_DIR/commpass/$play" "$vars"; then
    echo "[$(ts)] $slug: the tag's play lacks a variable of the point (undeclared): skipped" >&2
    continue
  fi
  run_point "$slug" "$play" "$vars"
done
echo "[$(ts)] registers done ($TREE): $(find "$OUT" -maxdepth 1 -name "registers-*.json" | wc -l) head-to-head, $(find "$OUT" -maxdepth 1 -name "dsm-*.json" | wc -l) sweep results"
