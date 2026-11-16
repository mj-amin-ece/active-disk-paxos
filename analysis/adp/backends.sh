#!/usr/bin/env bash
# The backend runs of report/ (Local validation run): the same binary over UDP and over AF_XDP. Each process runs in a
# network namespace of its own (analysis/adp/netns.sh), so every message crosses a veth pair and a bridge. Three
# members, the mix, at 1x1, 1x16, 1x64 and 2x16, three times per backend. These runs check that the protocol runs and
# keeps its counters on both backends; on veth pairs in one VM they say nothing of a backend's speed.
#
# Usage, as a user with sudo, from the repository root after `cmake --build --preset release`: bash
# analysis/adp/backends.sh. The report quotes the output from report/generated/local-backends.txt.
set -u
binary=./build/release/examples/adp_ycsb
bash analysis/adp/netns.sh up 7 > /dev/null || exit 1

for backend in udp afxdp; do
  for repetition in 1 2 3; do
    out="/tmp/backends-$backend-$repetition"
    rm -rf "$out"
    # A point that fails prints its reason on stderr, which stays visible; its progress lines do not.
    python3 analysis/adp/local.py "$binary" "$out" --netns --backend "$backend" --servers 3 --workloads mixed \
      --points 1x1 1x16 1x64 2x16 > /dev/null &
    runner=$!
    if [ "$backend" = afxdp ] && [ "$repetition" = 1 ]; then
      # The XDP program is attached while a point runs: its mode is on the interface's line.
      echo "== the XDP attachment of adpv1 during a run"
      mode=""
      for _ in $(seq 1 100); do
        mode=$(sudo ip netns exec adp1 ip link show adpv1 | head -1 | grep -o -E "xdp[a-z]*" | head -1)
        [ -n "$mode" ] && break
        sleep 0.2
      done
      echo "${mode:-none seen}"
    fi
    wait "$runner"
    echo "== $backend $repetition"
    table=$(python3 analysis/adp/campaign.py table "$out" 2> /dev/null | cut -d, -f2,6,7,9,10,11,16-21)
    echo "$table"
    if [ "$(echo "$table" | grep -c "^$backend,")" -ne 4 ]; then
      echo "!! $backend $repetition: a point is missing"
    fi
  done
done
bash analysis/adp/netns.sh down
