#!/usr/bin/env bash
# Two OS processes of examples/abd_ycsb, on ONE host, over loopback, on two
# different ports. It is the smallest configuration that exercises the whole
# multi-process path end to end. The path: (ip, port) identity, a peer list whose
# entries carry ports, self-matching by tuple, discovery between co-hosted
# processes, membership roles, real operations, per-process latency dumps.
#
# It is the local gate for `ansible/commpass/abd_ycsb.yaml`, which runs the
# same shape 19 times over: everything below except the machine count is what
# the play does on the cluster. Run it before spending cluster time.
#
# Two phases, because the play's shape and a run where both processes dump
# are not the same run:
#
#   A. ROLE SPLIT (what the play does): the member serves and generates NO
#      load (<clients> = 0, the role places the load), the client process
#      issues every operation. Expected: exactly one DSM-RESULT line, from the
#      client, and one dump. The member writes NO dump, which is the serving
#      contract.
#   B. BOTH LOAD (<clients> = 1): the member-side fallback rule kicks in. The
#      first <clients> peer-list entries also generate load, so BOTH
#      processes run the loop, print one DSM-RESULT line each and write a
#      dump each. The two files are distinct because the two processes carry
#      distinct peer-list names.
#
# Neither process ever exits on its own: both drop into `Commpass::run()` after
# printing. So this script waits for the result lines and then reaps them,
# exactly like the play's `timeout` + pkill.
#
# Usage: sudo tools/two_proc_smoke.sh   (also the ctest test `two_proc_smoke`, label privileged).
# Env:   BIN (the abd_ycsb binary; default build/$BUILD_PRESET/examples/abd_ycsb),
#        BUILD_PRESET (default debug), IFACE (lo), IP (127.0.0.1),
#        MEMBER_PORT (13301), CLIENT_PORT (13302), OPS (500), WARMUP (100),
#        DEADLINE (60).
#
# WARMUP defaults to non-zero ON PURPOSE: the dump check below still expects
# exactly OPS+1 lines. That pins that warm-up operations are excluded
# from the dump by design. A stale binary without the warm-up argument reads
# the extra positional as its payload and fails loudly.
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PRESET="${BUILD_PRESET:-debug}"
BIN="${BIN:-$REPO/build/$PRESET/examples/abd_ycsb}"   # ctest passes the built binary
IFACE="${IFACE:-lo}"
IP="${IP:-127.0.0.1}"
MEMBER_PORT="${MEMBER_PORT:-13301}"
CLIENT_PORT="${CLIENT_PORT:-13302}"
OPS="${OPS:-500}"
WARMUP="${WARMUP:-100}"
DEADLINE="${DEADLINE:-60}"

# Fixed workload knobs: workload A (so both kinds appear in the dump), a
# single register, and a 16-byte payload. Only the current payload set
# accepts that size, so a stale binary fails loudly here instead of subtly later.
BACKEND="${BACKEND:-udp}"   # udp | afxdp | rdma | io_uring (the example backend, when built)
MODE=message
GET_PCT=50
REGISTERS=1
DIST=zipf
PAYLOAD=16

PEERS=("s1=${IP}:${MEMBER_PORT}" "c01=${IP}:${CLIENT_PORT}")

member_pid=""
client_pid=""
failed=0

cleanup() {
  for pid in "$member_pid" "$client_pid"; do
    [ -n "$pid" ] || continue
    kill "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
  done
  member_pid=""
  client_pid=""
}
trap 'cleanup' EXIT

fail() {
  echo "SMOKE FAIL: $*" >&2
  failed=1
}

# grep -c exits 1 on "no match", which `set -e` would turn into an abort; the
# count it prints (0) is the answer we want.
# The count of result lines in a log, 0 for a log that cannot be read yet. The background child creates its log in
# its own redirection, so the first count may run before the file exists. An empty count would make the integer
# test fail and the wait end as satisfied, and the cleanup would kill the client mid-load.
count_results() {
  local n
  n=$(grep -c '^DSM-RESULT' "$1" 2>/dev/null) || true
  echo "${n:-0}"
}

# Wait for `expected` result lines in a log, giving up after DEADLINE seconds.
# Give up too as soon as the process is gone without having printed them. That is an
# abort: a bad payload size, a refused backend, a peer list it cannot find itself in.
wait_for_results() {
  local log="$1" pid="$2" expected="$3" waited=0
  while [ "$(count_results "$log")" -lt "$expected" ]; do
    if ! kill -0 "$pid" 2>/dev/null; then
      return 1
    fi
    if [ "$waited" -ge "$DEADLINE" ]; then
      return 1
    fi
    sleep 1
    waited=$((waited + 1))
  done
  return 0
}

check_dump() {
  local file="$1" name="$2" lines
  if [ ! -f "$file" ]; then
    fail "$name: no dump at $file"
    return
  fi
  if [ "$(head -n 1 "$file")" != "kind,us" ]; then
    fail "$name: dump header is '$(head -n 1 "$file")', expected 'kind,us'"
    return
  fi
  lines=$(wc -l < "$file")
  if [ "$lines" -ne $((OPS + 1)) ]; then
    fail "$name: dump has $lines lines, expected $((OPS + 1)) (header + $OPS ops)"
    return
  fi
  echo "  ok: $name dumped $OPS operations to $file"
}

# $1 = phase label, $2 = <clients> positional, $3 = 1 if the member loads too
phase() {
  local label="$1" clients="$2" member_loads="$3"
  local dump="$WORK/dump-$label" mlog="$WORK/member-$label.log" clog="$WORK/client-$label.log"
  local member_expected=0
  [ "$member_loads" -eq 1 ] && member_expected=1

  echo "== phase $label: member(port $MEMBER_PORT) + client(port $CLIENT_PORT), clients=$clients =="
  mkdir -p "$dump"
  : > "$mlog"   # the logs exist before the processes do: the wait loop reads them at once
  : > "$clog"

  "$BIN" "$IFACE" "$BACKEND" "$MODE" member "$MEMBER_PORT" "$GET_PCT" "$REGISTERS" \
      "$DIST" "$clients" "$OPS" "$WARMUP" "$PAYLOAD" "$dump" "${PEERS[@]}" > "$mlog" 2>&1 &
  member_pid=$!
  "$BIN" "$IFACE" "$BACKEND" "$MODE" client "$CLIENT_PORT" "$GET_PCT" "$REGISTERS" \
      "$DIST" "$clients" "$OPS" "$WARMUP" "$PAYLOAD" "$dump" "${PEERS[@]}" > "$clog" 2>&1 &
  client_pid=$!

  if ! wait_for_results "$clog" "$client_pid" 1; then
    fail "client (c01) printed no DSM-RESULT line within ${DEADLINE}s"
    tail -n 20 "$clog" >&2 || true
    tail -n 20 "$mlog" >&2 || true
    cleanup
    return
  fi
  if [ "$member_expected" -eq 1 ] && ! wait_for_results "$mlog" "$member_pid" 1; then
    fail "member (s1) printed no DSM-RESULT line within ${DEADLINE}s"
    tail -n 20 "$mlog" >&2 || true
    cleanup
    return
  fi
  cleanup

  local got_client got_member
  got_client=$(count_results "$clog")
  got_member=$(count_results "$mlog")
  [ "$got_client" -eq 1 ] || fail "client printed $got_client DSM-RESULT lines, expected 1"
  [ "$got_member" -eq "$member_expected" ] \
      || fail "member printed $got_member DSM-RESULT lines, expected $member_expected"

  # The role and the bound port travel in the line: this is what proves the
  # two processes took DIFFERENT identities off one peer list.
  grep -q "member_role=client port=$CLIENT_PORT" "$clog" \
      || fail "client's line lacks member_role=client port=$CLIENT_PORT: $(grep '^DSM-RESULT' "$clog" || true)"
  # ops and warmup travel adjacently: this is what proves the warm-up ran (its
  # count reached the line) and stayed out of the measured op count.
  grep -q " ops=$OPS warmup=$WARMUP " "$clog" \
      || fail "client's line lacks ops=$OPS warmup=$WARMUP: $(grep '^DSM-RESULT' "$clog" || true)"
  if [ "$member_expected" -eq 1 ]; then
    grep -q "member_role=member port=$MEMBER_PORT" "$mlog" \
        || fail "member's line lacks member_role=member port=$MEMBER_PORT"
  fi

  check_dump "$dump/c01.csv" "client (c01)"
  if [ "$member_expected" -eq 1 ]; then
    check_dump "$dump/s1.csv" "member (s1)"
  elif [ -f "$dump/s1.csv" ]; then
    fail "member wrote $dump/s1.csv but clients=0 means it only serves"
  else
    echo "  ok: member (s1) served without generating load (no dump, no result line)"
  fi

  grep '^DSM-RESULT' "$clog" | sed 's/^/  /'
  [ "$member_expected" -eq 1 ] && { grep '^DSM-RESULT' "$mlog" | sed 's/^/  /'; } || true
}

if [ "$(id -u)" -ne 0 ]; then
  # 77 is ctest's skip code (SKIP_RETURN_CODE in tests/CMakeLists.txt): the
  # smoke is a privileged test, like the rest of that label.
  echo "SMOKE SKIP: needs root (the backends bind and probe the NIC): sudo $0" >&2
  exit 77
fi
if [ ! -x "$BIN" ]; then
  echo "SMOKE FAIL: $BIN not built -- run: cmake --build --preset $PRESET" >&2
  exit 1
fi

WORK="$(mktemp -d /tmp/two-proc-smoke.XXXXXX)"
echo "abd_ycsb two-process smoke: $BIN over $IFACE ($IP), work dir $WORK"

phase A 0 0
phase B 1 1

if [ "$failed" -ne 0 ]; then
  echo "SMOKE FAIL: see $WORK for the logs and dumps" >&2
  exit 1
fi

rm -rf "$WORK"
echo "SMOKE PASS: two processes, two ports, one host -- role split and member-fallback both green"
