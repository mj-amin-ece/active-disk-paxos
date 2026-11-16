#!/usr/bin/env bash
# The comparison of the bonus in report/: Disk Paxos (dp_ycsb) against Active Disk Paxos with the ranked read
# (adp_ycsb). Three members run on the loopback, with 64 keys and 16-byte values, three runs of each point. The points
# are one and two clients with one operation in flight each, over the three workloads. A last point has two clients
# with 8 in flight each on the mix. It prints a header line per run, then each client's record line.
#
# Usage, from the repository root after `cmake --build --preset release`: bash analysis/dp/compare.sh. The report
# quotes the output from report/generated/local-dp-comparison.txt.
set -u
bin=./build/release/examples
members=(s1=127.0.0.1:16901 s2=127.0.0.1:16902 s3=127.0.0.1:16903)

# run <protocol> <clients> <outstanding> <get_pct> <run>: the members and the clients, then the clients' records.
run() {
  local protocol=$1 clients=$2 outstanding=$3 percent=$4 repetition=$5
  local peers=("${members[@]}" c01=127.0.0.1:16904)
  [ "$clients" = 2 ] && peers+=(c02=127.0.0.1:16905)
  local words
  if [ "$protocol" = dp ]; then
    words=("$percent" 64 uniform "$outstanding" 20000 2000 16 /tmp/dp-compare-dump)
  else
    words=("$percent" 64 uniform ranked "$outstanding" 20000 2000 16 /tmp/dp-compare-dump)
  fi
  local binary="$bin/${protocol}_ycsb"
  rm -f /tmp/dp-compare-*.log
  local port
  for port in 16901 16902 16903; do
    "$binary" lo udp member "$port" "${words[@]}" "${peers[@]}" > "/tmp/dp-compare-m$port.log" 2>&1 &
  done
  for port in $(seq 16904 $((16903 + clients))); do
    "$binary" lo udp client "$port" "${words[@]}" "${peers[@]}" > "/tmp/dp-compare-c$port.log" 2>&1 &
  done
  local tries=900
  while [ "$tries" -gt 0 ] && [ "$(cat /tmp/dp-compare-c*.log | grep -c -E '^(DP|ADP)-RESULT')" -lt "$clients" ]; do
    sleep 0.1
    tries=$((tries - 1))
  done
  echo "== $protocol clients=$clients outstanding=$outstanding pct=$percent run=$repetition"
  grep -h -E '^(DP|ADP)-RESULT' /tmp/dp-compare-c*.log
  # The pattern names the processes, not this script.
  pkill -f "$binary lo udp" || true
  sleep 0.5
}

for repetition in 1 2 3; do
  for clients in 1 2; do
    for percent in 100 0 50; do
      run dp "$clients" 1 "$percent" "$repetition"
      run adp "$clients" 1 "$percent" "$repetition"
    done
  done
  run dp 2 8 50 "$repetition"
  run adp 2 8 50 "$repetition"
done
