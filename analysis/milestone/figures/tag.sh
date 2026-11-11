#!/usr/bin/env bash
# The paper's tag beside the tree: a worktree of the tag (paper-2026-09) at /tmp/commpass-paper for its own plays.
# The script also checks that every node of the tier holds the tag's tree built at /local/commpass-paper. A fresh tier
# needs `just deploy` and `just build` of the tag's worktree with base_dir=/local/commpass-paper.
# Usage: tag.sh <tier>
set -u
T=$1
REPO=$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)
INV=$REPO/ansible/inventories/$T.yaml
: "${COMMPASS_CLOUDLAB_USER:?set COMMPASS_CLOUDLAB_USER to the CloudLab user the tier is reached as}"
if [ ! -d /tmp/commpass-paper ]; then
  git -C "$REPO" worktree add /tmp/commpass-paper paper-2026-09 || exit 1
fi
echo "the tag's worktree: $(git -C /tmp/commpass-paper rev-parse --short HEAD) ($(git -C /tmp/commpass-paper describe --tags --always))"
missing=$(cd "$REPO/ansible" && ANSIBLE_INVENTORY=$INV uv --project ../cloudlab run ansible all -m stat -a "path=/local/commpass-paper/build/release/examples/abd" 2>/dev/null | python3 -c '
import json, re, sys
text = sys.stdin.read()
for host, body in re.findall(r"^(\S+) \| SUCCESS => (\{.*?\n\})", text, re.M | re.S):
    if not json.loads(body).get("stat", {}).get("exists"): print(host)')
if [ -n "$missing" ]; then
  echo "tag.sh: the tag's tree is not built at /local/commpass-paper on: $(echo "$missing" | tr '\n' ' ')" >&2
  exit 2
fi
echo "the tag's tree is on every node of $T"
