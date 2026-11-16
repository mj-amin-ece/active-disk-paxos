#!/usr/bin/env bash
# Network namespaces for the local runs over AF_XDP: one per process, so each owns an interface of its own, as AF_XDP
# needs. Namespace adp<i> holds the veth end adpv<i> with address 10.77.0.<i>/24; the other ends join the bridge adpbr.
# Traffic between the processes then crosses real interfaces, where on the loopback it would not. `local.py --netns`
# runs process <i> of a point (the members first, then the clients) in adp<i>.
#
# Usage, as a user with sudo: bash analysis/adp/netns.sh up [count, 7 by default] | down.
set -eu

down() {
  local i
  for i in $(seq 1 7); do
    sudo ip netns del "adp$i" 2> /dev/null || true
  done
  sudo ip link del adpbr 2> /dev/null || true
}

up() {
  local count=$1 i
  if [ "$count" -lt 1 ] || [ "$count" -gt 7 ]; then
    echo "netns.sh: from 1 to 7 namespaces" >&2
    exit 1
  fi
  down
  sudo ip link add adpbr type bridge
  sudo ip link set adpbr up
  for i in $(seq 1 "$count"); do
    sudo ip netns add "adp$i"
    sudo ip link add "adpv$i" type veth peer name "adpb$i"
    sudo ip link set "adpv$i" netns "adp$i"
    sudo ip link set "adpb$i" master adpbr
    sudo ip link set "adpb$i" up
    sudo ip netns exec "adp$i" ip addr add "10.77.0.$i/24" dev "adpv$i"
    sudo ip netns exec "adp$i" ip link set "adpv$i" up
    sudo ip netns exec "adp$i" ip link set lo up
  done
  sudo ip netns exec adp1 ping -c 1 -W 1 "10.77.0.$count" > /dev/null
  echo "namespaces adp1 to adp$count are up"
}

case "${1:-}" in
  up) up "${2:-7}" ;;
  down) down ;;
  *)
    echo "usage: netns.sh up [count] | down" >&2
    exit 1
    ;;
esac
