#!/usr/bin/env bash
# `just check-ubuntu`: the check of a commit in a container of the workflow's environment (tools/ci/Dockerfile).
# Docker builds the image once. The container clones this repository at the commit, so what is not committed is not
# checked. Every line of `just check` runs whatever the others did. The logs go to build/ci/, one per step, with
# summary.txt.
# Usage: run.sh [commit]   (default: HEAD)
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
commit=$(git -C "$root" rev-parse "${1:-HEAD}") || exit 2
command -v docker > /dev/null || { echo "check-ubuntu needs docker" >&2; exit 2; }
mkdir -p "$root/build/ci"

docker build -q -t commpass-ci "$root/tools/ci" > "$root/build/ci/image.log" 2>&1 || {
  echo "the image did not build: build/ci/image.log" >&2
  exit 2
}
# The clone with its build trees and the tools' caches live in two volumes, kept from one run to the next.
docker run --rm -v "$root:/src:ro" -v "$root/build/ci:/out" \
  -v commpass-ci-work:/home/ubuntu/work -v commpass-ci-cache:/home/ubuntu/.cache \
  commpass-ci bash /src/tools/ci/inside.sh "$commit"
status=$?
echo "the logs: build/ci/ (summary.txt, one file per step)"
exit $status
