#!/usr/bin/env bash
# Runs inside the container of `just check-ubuntu`: the workflow's steps on one commit of the repository mounted at
# /src. The clone and its build trees stay in a volume, so the next run builds what changed.
# Usage: inside.sh <commit>
set -u
commit=$1
out=/out
rm -f "$out"/*.log "$out"/summary.txt
git config --global --add safe.directory '*'
if [ ! -d commpass/.git ]; then git clone -q /src commpass || exit 2; fi
cd commpass || exit 2
git fetch -q /src "$commit" && git checkout -q -f FETCH_HEAD && git clean -q -fd -e build || exit 2

# One line per step, on the standard output and in the summary.
note() { echo "$1" | tee -a "$out/summary.txt"; }
failed=0
note "commit $(git rev-parse --short HEAD), $(just --version), $(cmake --version | head -1), $(python3 --version)"

pip install -q --break-system-packages -r docs/internal/requirements.txt > "$out/00-docs-requirements.log" 2>&1
status=$?
note "exit $status: pip install the docs requirements"
[ $status -eq 0 ] || failed=1

just setup > "$out/00-just-setup.log" 2>&1
status=$?
note "exit $status: just setup"
[ $status -eq 0 ] || failed=1

python3 tools/ci/steps.py "$out" || failed=1
exit $failed
