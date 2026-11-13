#!/usr/bin/env bash
# The ablations of report/ (Local validation run): the release binary as it is, then without the refresh, without the
# catch-up and without the landing prediction. Each runs on n = 3 with the mix at 1x1, 1x16 and 2x64, three times.
# Each variant is built from a copy of the core with one rule switched off; the core is restored afterwards. Run from
# the repository root; report/make_tables.py reads the output from report/generated/local-ablation.txt.
set -u
core=examples/protocols/active_disk_paxos_core.h
cp "$core" /tmp/ablation-core.h
trap 'cp /tmp/ablation-core.h "$core"' EXIT

# variant <name> <python statement editing the text s>: build adp_ycsb with the edit and keep the binary. An edit
# that changes nothing stops the script: the variant would silently be the final binary.
variant() {
  python3 - "$core" "$2" <<'PY' || { echo "ablation: the edit of variant $1 did not apply" >&2; exit 1; }
import sys
path, code = sys.argv[1], sys.argv[2]
s = open(path).read()
before = s
exec(code)
assert s != before, "the edit changed nothing"
open(path, "w").write(s)
PY
  cmake --build --preset release --target adp_ycsb > /dev/null && cp build/release/examples/adp_ycsb "/tmp/adp_$1"
  cp /tmp/ablation-core.h "$core"
}

variant norefresh 's = s.replace("MAX_REFRESHES = 4;", "MAX_REFRESHES = 0;")'
variant nocatchup 's = s.replace("if (m_after_backoff) {", "if (false) {")'
variant noprediction 's = s.replace("      if (m_in_flight[replica]) {\n        m_known[replica] = desired_slot", "      if (false) {\n        m_known[replica] = desired_slot")'
cmake --build --preset release --target adp_ycsb > /dev/null && cp build/release/examples/adp_ycsb /tmp/adp_final

for name in final norefresh nocatchup noprediction; do
  for repetition in 1 2 3; do
    rm -rf "/tmp/ablation-$name-$repetition"
    python3 analysis/adp/local.py "/tmp/adp_$name" "/tmp/ablation-$name-$repetition" --servers 3 --workloads mixed \
      --points 1x1 1x16 2x64 > /dev/null 2>&1
    echo "== $name $repetition"
    python3 analysis/adp/campaign.py table "/tmp/ablation-$name-$repetition" | cut -d, -f6-11,16-20
  done
done
