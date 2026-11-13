#!/usr/bin/env bash
# The high-contention run of report/ (Local validation run): the ranked read, then the fast read, three times each.
# Each run has 3 members and 2 clients on the loopback, 8 operations in flight per client over only 8 registers, and
# a 50/50 mix. Each client measures 200 000 operations; both keep their load on until the kill, so their windows run under
# each other's load. Run from the repository root after `cmake --build --preset release`; report/make_tables.py reads
# its output from report/generated/local-contention.txt.
set -u
binary=./build/release/examples/adp_ycsb
peers=(s1=127.0.0.1:16601 s2=127.0.0.1:16602 s3=127.0.0.1:16603 c01=127.0.0.1:16604 c02=127.0.0.1:16605)
# wait_for_lines <seconds> <log>...: wait until every log holds its record line, then print them in order. A client
# keeps serving after its line, so the line is the end of its run, not its exit.
wait_for_lines() {
  local tries=$(($1 * 10))
  shift
  while [ "$tries" -gt 0 ] && [ "$(cat "$@" 2> /dev/null | grep -c RESULT)" -lt $# ]; do
    sleep 0.1
    tries=$((tries - 1))
  done
  grep -h -m 1 RESULT "$@"
}

for reads in ranked fast; do
  for repetition in 1 2 3; do
    echo "== $reads $repetition"
    words=(50 8 uniform "$reads" 8 200000 2000 16 /tmp/contention)
    rm -f /tmp/contention-c01.log /tmp/contention-c02.log
    for port in 16601 16602 16603; do
      "$binary" lo udp member "$port" "${words[@]}" "${peers[@]}" > "/tmp/contention-member-$port.log" 2>&1 &
    done
    "$binary" lo udp client 16604 "${words[@]}" "${peers[@]}" > /tmp/contention-c01.log 2>&1 &
    "$binary" lo udp client 16605 "${words[@]}" "${peers[@]}" > /tmp/contention-c02.log 2>&1 &
    wait_for_lines 120 /tmp/contention-c01.log /tmp/contention-c02.log
    pkill -f "$binary" || true
    sleep 0.5
  done
done
