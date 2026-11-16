#!/usr/bin/env bash
# The backend runs of report/ (Local validation run): the same binary over UDP and over AF_XDP. Each process runs in a
# network namespace of its own (analysis/adp/netns.sh), so every message crosses a veth pair and a bridge. Three
# members, the mix, at 1x1, 1x16, 1x64 and 2x16, three times per backend. These runs check that the protocol and its
# counters behave alike on both backends; on veth pairs in one VM they say nothing of a backend's speed.
#
# Usage, as a user with sudo, from the repository root after `cmake --build --preset release`: bash
# analysis/adp/backends.sh. The report quotes the output from report/generated/local-backends.txt.
set -u
binary=./build/release/examples/adp_ycsb
bash analysis/adp/netns.sh up 7 > /dev/null

for backend in udp afxdp; do
  for repetition in 1 2 3; do
    out="/tmp/backends-$backend-$repetition"
    rm -rf "$out"
    python3 analysis/adp/local.py "$binary" "$out" --netns --backend "$backend" --servers 3 --workloads mixed \
      --points 1x1 1x16 1x64 2x16 > /dev/null 2>&1 &
    runner=$!
    if [ "$backend" = afxdp ] && [ "$repetition" = 1 ]; then
      # The XDP program is attached while the first point runs: its mode is on the interface's line.
      sleep 8
      echo "== the XDP attachment of adpv1 during a run"
      sudo ip netns exec adp1 ip link show adpv1 | head -1 | grep -o -E "xdp[a-z]*" | head -1
    fi
    wait "$runner"
    echo "== $backend $repetition"
    python3 analysis/adp/campaign.py table "$out" 2> /dev/null | cut -d, -f2,6,7,9,10,11,16-21
  done
done
bash analysis/adp/netns.sh down
