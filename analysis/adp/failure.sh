#!/usr/bin/env bash
# The failure runs of report/ (Limitations: failures). Three members and one client on the loopback, 8 operations in
# flight on 1024 registers, a 50/50 mix. A first run kills nobody: the baseline. A second kills one member in the
# middle of the client's window, and checks that the kill fell inside the window and that the member is gone. A third
# kills two of the three. With one member down, a majority of two remains and every round can still close. With two down, none can.
# It prints the client's record, or the lines it printed instead of one.
#
# Usage: bash analysis/adp/failure.sh, from the repository root after `cmake --build --preset release`. The report
# quotes the output from report/generated/local-failure.txt.
set -u
binary=./build/release/examples/adp_ycsb
peers=(s1=127.0.0.1:16701 s2=127.0.0.1:16702 s3=127.0.0.1:16703 c01=127.0.0.1:16704)
words=(50 1024 uniform ranked 8 1000000 2000 16 /tmp/failure-dump)

# run <label> <members to kill>...: the cluster, the kills 8 s after the start, then the outcome.
run() {
  local label=$1
  shift
  rm -f /tmp/failure-*.log
  local port
  for port in 16701 16702 16703; do
    "$binary" lo udp member "$port" "${words[@]}" "${peers[@]}" > "/tmp/failure-m$port.log" 2>&1 &
    echo $! > "/tmp/failure-m$port.pid"
  done
  "$binary" lo udp client 16704 "${words[@]}" "${peers[@]}" > /tmp/failure-c.log 2>&1 &
  local client=$!
  sleep 8
  local port_killed killed_ms
  killed_ms=$(date +%s%3N)
  for port_killed in "$@"; do
    kill -9 "$(cat "/tmp/failure-m$port_killed.pid")"
  done
  sleep 0.2
  for port_killed in "$@"; do
    if kill -0 "$(cat "/tmp/failure-m$port_killed.pid")" 2> /dev/null; then
      echo "!! the member on port $port_killed survived its kill"
    fi
  done
  local waited=0
  while [ "$waited" -lt 60 ] && ! grep -q ADP-RESULT /tmp/failure-c.log && kill -0 "$client" 2> /dev/null; do
    sleep 1
    waited=$((waited + 1))
  done
  if [ $# -eq 0 ]; then
    echo "== $label: no member killed"
  else
    echo "== $label: killed the members on ports $* at $killed_ms ms since the epoch (8 s after the start)"
  fi
  if grep -q ADP-RESULT /tmp/failure-c.log; then
    local record start end
    record=$(grep -m 1 ADP-RESULT /tmp/failure-c.log)
    echo "$record"
    start=$(echo "$record" | sed -E 's/.* window_start_ms=([0-9]+).*/\1/')
    end=$(echo "$record" | sed -E 's/.* window_end_ms=([0-9]+).*/\1/')
    if [ $# -gt 0 ]; then
      if [ "$killed_ms" -ge "$start" ] && [ "$killed_ms" -le "$end" ]; then
        echo "the kill fell inside the window, $((killed_ms - start)) ms after it opened ($((end - start)) ms long)"
      else
        echo "!! the kill fell outside the window: the run measured no failure"
      fi
    fi
  elif kill -0 "$client" 2> /dev/null; then
    echo "no record after 60 s more; the client is still running"
  else
    echo "the client exited:"
    grep -v "buffer clamped" /tmp/failure-c.log | sed -e 's/\x1b\[[0-9;]*m//g' | tail -3
  fi
  pkill -f "$binary lo udp" || true
  sleep 1
}

run "all three members up"
run "one of three members down" 16703
run "two of three members down" 16702 16703
