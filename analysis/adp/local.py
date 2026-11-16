#!/usr/bin/env python3
"""The Active Disk Paxos campaign on one Linux host, over UDP on the loopback: the cluster's grid without a cluster.

Each point starts the member processes and the client processes of `examples/adp_ycsb` on 127.0.0.1. It waits for one
`ADP-RESULT` line per client and kills them all. Then it writes a result file in the shape of the `commpass_run` role:
the variables of the run and the record lines, without node probes. `campaign.py table` and `campaign.py plot` read
it like the file of a cluster. Every process shares the cores of the host and the loopback of its kernel. The numbers
therefore check the pipeline and the shape of the protocol (rounds, aborts, the replica count), not a datacenter.

The ladder is the campaign's (`campaign.ladder`) with `--clients` client processes at most, or the `--points` given as
CxN words. A client keeps its load after its line, so the kill comes once every client printed one.

With `--netns`, process i of a point (the members first, then the clients) runs as root in the network namespace
adp<i> of `analysis/adp/netns.sh`, on its interface adpv<i> at 10.77.0.<i>. That is how AF_XDP runs on one host: each
process owns an interface. `--backend` picks the backend word (udp without `--netns`).

Usage: local.py <binary> <out> [--servers 1 3 5] [--workloads read write mixed] [--clients 2] [--depth 16]
                [--points 1x1 2x64] [--ops 20000] [--netns --backend afxdp]
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from datetime import UTC, datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from campaign import CLIENT_DEPTH, OUTSTANDING, WORKLOADS, ladder

BASE_PORT = 15400


def parse_record(line: str) -> dict[str, str] | None:
    """The fields of an ADP-RESULT line, or None for any other line."""
    words = line.split()
    if not words or words[0] != "ADP-RESULT":
        return None
    return dict(word.split("=", 1) for word in words[1:])


def run_point(args: argparse.Namespace, servers: int, workload: str, clients: int, outstanding: int) -> None:
    """One load point: start the processes, wait for the client lines, write the result file and the dumps."""
    slug = f"{args.backend}_n{servers}_{workload}_{args.reads}_c{clients}_o{outstanding}"
    out = Path(args.out)
    result_path = out / f"{slug}.json"
    if result_path.exists():
        return
    dump_dir = out / slug
    dump_dir.mkdir(parents=True, exist_ok=True)

    names = [f"s{index + 1}" for index in range(servers)] + [f"c{index + 1:02d}" for index in range(clients)]
    if args.netns:
        # Each process has an address of its own, so they all take the same port.
        addresses = {name: f"10.77.0.{index + 1}" for index, name in enumerate(names)}
        ports = dict.fromkeys(names, BASE_PORT)
    else:
        addresses = dict.fromkeys(names, "127.0.0.1")
        ports = {name: BASE_PORT + index for index, name in enumerate(names)}
    peers = [f"{name}={addresses[name]}:{ports[name]}" for name in names]
    tail = [
        str(WORKLOADS[workload]),
        str(args.registers),
        "uniform",
        args.reads,
        str(outstanding),
        str(args.ops),
        str(args.warmup),
        str(args.payload),
        str(dump_dir),
    ]
    started = datetime.now(UTC).isoformat(timespec="seconds").replace("+00:00", "Z")
    processes = {}
    for index, name in enumerate(names):
        role = "member" if name.startswith("s") else "client"
        if args.netns:
            prefix = ["sudo", "ip", "netns", "exec", f"adp{index + 1}"]
            iface = f"adpv{index + 1}"
        else:
            prefix, iface = [], "lo"
        command = [*prefix, args.binary, iface, args.backend, role, str(ports[name]), *tail, *peers]
        log = (dump_dir / f"{name}.log").open("w")
        processes[name] = (subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT), log)

    records = []
    deadline = time.monotonic() + args.timeout
    try:
        while time.monotonic() < deadline:
            records = []
            for name in names[servers:]:
                for line in (dump_dir / f"{name}.log").read_text().splitlines():
                    fields = parse_record(line)
                    if fields is not None:
                        records.append({"host": name, "prefix": "ADP-RESULT", "fields": fields})
            if len(records) == clients:
                break
            time.sleep(0.2)
    finally:
        if args.netns:
            # A kill of sudo does not reach the program it started: kill every process of the point's namespaces.
            for index in range(len(names)):
                pids = subprocess.run(
                    ["sudo", "ip", "netns", "pids", f"adp{index + 1}"], capture_output=True, text=True, check=False
                ).stdout.split()
                if pids:
                    subprocess.run(["sudo", "kill", "-9", *pids], check=False)
        for process, log in processes.values():
            process.kill()
            process.wait()
            log.close()

    if len(records) != clients:
        print(f"!! {slug}: {len(records)} of {clients} client lines", file=sys.stderr)
        return
    variables = {
        "backend": args.backend,
        "get_pct": str(WORKLOADS[workload]),
        "servers": str(servers),
        "clients": str(clients),
        "outstanding": str(outstanding),
        "reads": args.reads,
        "registers": str(args.registers),
        "dist": "uniform",
        "ops": str(args.ops),
        "warmup": str(args.warmup),
        "payload": str(args.payload),
        "client_procs": "1",
        "use_ipoib": "false",
        "node_count": str(len(names)),
    }
    finished = datetime.now(UTC).isoformat(timespec="seconds").replace("+00:00", "Z")
    result = {
        "schema": 1,
        "run": {
            "started": started,
            "finished": finished,
            "tier": "local",
            "play": "local.py",
            "variables": variables,
            "commit": "local",
            "dirty": True,
        },
        "nodes": [],
        "records": records,
        "raw": {},
    }
    result_path.write_text(json.dumps(result, indent=1) + "\n")
    thr = sum(float(record["fields"]["thr_ops_s"]) for record in records)
    print(f"{slug}: {thr:.0f} ops/s", flush=True)


def main() -> int:
    """Run the local grid."""
    top = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    top.add_argument("binary")
    top.add_argument("out")
    top.add_argument("--servers", nargs="+", type=int, default=[1, 3, 5])
    top.add_argument("--workloads", nargs="+", default=list(WORKLOADS), choices=list(WORKLOADS))
    top.add_argument("--reads", default="ranked", choices=["ranked", "fast"])
    top.add_argument("--clients", type=int, default=2, help="the most client processes of the ladder")
    top.add_argument("--depth", type=int, default=CLIENT_DEPTH, choices=OUTSTANDING, help="the multi-client rungs' N")
    top.add_argument("--points", nargs="+", help="CxN words instead of the ladder, e.g. 1x1 1x16 2x64")
    top.add_argument("--registers", type=int, default=1024)
    top.add_argument("--ops", type=int, default=20000)
    top.add_argument("--warmup", type=int, default=2000)
    top.add_argument("--payload", type=int, default=16)
    top.add_argument("--timeout", type=float, default=120.0)
    top.add_argument("--netns", action="store_true", help="one network namespace per process (analysis/adp/netns.sh)")
    top.add_argument("--backend", default="udp", choices=["udp", "afxdp", "rdma"], help="the backend word")
    args = top.parse_args()
    if args.backend != "udp" and not args.netns:
        top.error("a backend other than udp needs --netns: on the loopback every process shares one interface")
    if args.netns and args.backend == "rdma":
        top.error("rdma does not run between namespaces (Soft-RoCE stays in the first one): use a cluster of VMs")

    if args.points:
        points = [tuple(int(part) for part in word.split("x")) for word in args.points]
    else:
        points = ladder(args.clients, args.depth)
    if args.netns and max(args.servers) + max(clients for clients, _ in points) > 7:
        top.error("--netns has seven namespaces (netns.sh): the members and the clients of a point must fit in them")
    Path(args.out).mkdir(parents=True, exist_ok=True)
    for servers in args.servers:
        for workload in args.workloads:
            for clients, outstanding in points:
                run_point(args, servers, workload, clients, outstanding)
    return 0


if __name__ == "__main__":
    sys.exit(main())
