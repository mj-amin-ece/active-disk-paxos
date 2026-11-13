#!/usr/bin/env bash
# The unloaded comparison of report/ (Local validation run): CAS-ABD (abd_ycsb) against Active Disk Paxos (adp_ycsb)
# with both reads, three times each. Each run has 3 members and 1 client on the loopback, one operation in flight, 64
# registers and 16-byte values. Run from the repository root after `cmake --build --preset release`; it prints one line per
# protocol, workload and repetition, which report/make_tables.py reads from report/generated/local-abd-comparison.txt.
set -u
bin=./build/release/examples
peers=(s1=127.0.0.1:16501 s2=127.0.0.1:16502 s3=127.0.0.1:16503 c01=127.0.0.1:16504)

# wait_for_line <log> <seconds>: print the record line of <log> once it is there. A client keeps serving after its
# line, so the line is the end of its run, not its exit.
wait_for_line() {
  local log=$1 tries=$(($2 * 10))
  while [ "$tries" -gt 0 ] && ! grep -q RESULT "$log" 2> /dev/null; do
    sleep 0.1
    tries=$((tries - 1))
  done
  grep -m 1 RESULT "$log"
}

# run <binary> <member words> <client words> <words after the port>: three members and the client in the
# background; the client's record line on stdout.
run() {
  local binary=$1 member_words=$2 client_words=$3
  shift 3
  local port
  for port in 16501 16502 16503; do
    # shellcheck disable=SC2086 # the role words are split on purpose
    "$bin/$binary" lo udp $member_words "$port" "$@" "${peers[@]}" > "/tmp/compare-member-$port.log" 2>&1 &
  done
  # shellcheck disable=SC2086
  "$bin/$binary" lo udp $client_words 16504 "$@" "${peers[@]}" > /tmp/compare-client.log 2>&1 &
  wait_for_line /tmp/compare-client.log 60
  pkill -f "$bin/$binary" || true
  sleep 0.5
}

for repetition in 1 2 3; do
  for percent in 100 0 50; do
    echo "abd pct=$percent rep=$repetition: $(run abd_ycsb 'message member' 'message client' "$percent" 64 uniform 0 20000 2000 16 /tmp/compare-abd)"
    echo "adp-ranked pct=$percent rep=$repetition: $(run adp_ycsb member client "$percent" 64 uniform ranked 1 20000 2000 16 /tmp/compare-adp)"
    if [ "$percent" != 0 ]; then
      echo "adp-fast pct=$percent rep=$repetition: $(run adp_ycsb member client "$percent" 64 uniform fast 1 20000 2000 16 /tmp/compare-adp)"
    fi
  done
done
