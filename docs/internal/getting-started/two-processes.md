# Two processes on one host

!!! info "Source of truth"
    [`examples/abd_classic.cpp`](https://github.com/swystems/commpass/blob/main/examples/abd_classic.cpp),
    the program this page runs twice.
    [`include/system/peer_list.h`](https://github.com/swystems/commpass/blob/main/include/system/peer_list.h)
    (`resolve_peer_list`: how a process finds its own entry).
    [`tools/two_proc_smoke.sh`](https://github.com/swystems/commpass/blob/main/tools/two_proc_smoke.sh),
    the test of the same shape.

The [quick start](quick-start.md) ran one node, which has no peers and no backend.
This page runs two processes on one host.
They find each other over the loopback interface and exchange messages over UDP.
Neither needs root.

## Run

The program is `abd_classic`.
One process hosts a replica of a register, and the other reads and writes it by messages.
Start the two in two terminals, in either order:

```sh
# terminal 1, the server: the process on port 14411
./build/debug/examples/abd_classic lo udp 14411 1 50 1000 100 /tmp/abd-dump s1=127.0.0.1:14411 c1=127.0.0.1:14412

# terminal 2, the client: the process on port 14412
./build/debug/examples/abd_classic lo udp 14412 1 50 1000 100 /tmp/abd-dump s1=127.0.0.1:14411 c1=127.0.0.1:14412
```

The two command lines differ in one word, the port.
The words, in order:

| Word | Here | Meaning |
|---|---|---|
| `<iface>` | `lo` | the interface `init` describes and binds |
| `<backend>` | `udp` | the backend asked for: `udp`, `afxdp`, `rdma` or `auto` |
| `<port>` | `14411`, `14412` | the UDP port this process binds (`Options::port`) |
| `<servers>` | `1` | how many entries of the peer list, counted from the first, host the replica; the others are clients |
| `<get_pct>` | `50` | the share of reads among the operations, in percent |
| `<ops>` | `1000` | the operations the client measures |
| `<warmup>` | `100` | the operations the client runs first and does not measure |
| `<dump_dir>` | `/tmp/abd-dump` | where the client writes its latencies; the program creates it |
| the peers | `s1=... c1=...` | one `name=ip:port` entry per process, this one included |

## What each process prints

The server prints nothing of its own and serves until it is stopped.
The client prints one result line after its last operation:

```
DSM-RESULT role=c node=c1 backend=udp mode=classic port=14412 workload=50 servers=1 registers=1 payload=2 ops=1000 warmup=100 gets=506 updates=494 fast_reads=506 thr_ops_s=3758 p50_us=57.65 p99_us=2219.10 p999_us=3723.44 get_p50_us=30.23 get_p99_us=1474.01 get_p999_us=2745.45 upd_p50_us=59.75 upd_p99_us=2219.10 upd_p999_us=3259.62
```

The timings differ from run to run.
`node=c1` is the name the peer list gives this process.
[Records → `DSM-RESULT`](../reference/records.md#dsm-result) explains every field.
The client also writes `/tmp/abd-dump/c1.csv`: a header and one line per measured operation.

Both processes stay up after the result line.
Stop each with Ctrl-C.

Without root both also print two warnings first, on a host whose socket buffer limits are below 16 MiB:

```
[WARNING] UDP receive buffer clamped: requested 16777216 B, kernel granted 8388608 B; raise net.core.rmem_max or run privileged
[WARNING] UDP send buffer clamped: requested 16777216 B, kernel granted 8388608 B; raise net.core.wmem_max or run privileged
```

They are harmless here.
The UDP backend asks for 16 MiB socket buffers (`Options::udp_socket_buffer`).
The kernel gives an unprivileged process no more than `net.core.rmem_max` and `net.core.wmem_max` allow.

## How the two find each other

Both processes get the same peer list, and each finds its own entry in it.
A process is identified by the IP address of its interface and the port it binds, not by its name.
The process on port 14411 is therefore `s1`, and the one on port 14412 is `c1`.
An entry without a port means port 13254, the default.
Two processes on one host must both name their ports.

`init` then runs discovery: each process sends its record to every other entry and waits for the answers.
It re-sends every 150 ms, which is why the start order does not matter.
A process started alone waits in `init` and prints nothing until its peer arrives.
[Lifecycle → Peer addresses](../programming-model/lifecycle.md#peer-addresses) and
[Lifecycle → Discovery](../programming-model/lifecycle.md#discovery) describe both steps.

## The backend

The word `udp` names the UDP backend.
Both processes get the same word, like every word but the port.
`backend=udp` in the result line repeats that word.
It is not the choice of the library: with `auto` the line reads `backend=auto`.

Under `auto` the library chooses the first of RDMA, AF_XDP and UDP that every process supports.
On `lo` without root that is UDP.
The loopback has no RDMA device, and a process without the privilege to attach XDP programs does not offer AF_XDP.
The `pingpong` run below prints the backend the library chose.
[Backends](../programming-model/backends.md) describes the three and the choice.

## One process, two instances

`pingpong --pair` is a different thing.
It runs both parties as two instances inside one process, each on its own port.
Without `--backend` the library chooses the backend:

```sh
./build/debug/examples/pingpong lo 1000 --pair
```

Apart from the warnings of each instance, it prints:

```
Discovery completed; backend: UDP (two instances in one process)
Elapsed: 66692 us over 1000 round-trips, window 1
Avg round-trip: 66.692 us (one-way ~33.346 us)
```

Of the examples that take a peer list, only `abd_classic` and `abd_ycsb` take a port word.
The others run one process per host.

## Next

- [Troubleshooting](troubleshooting.md): what a failed start prints and how to fix it.
- [Test VM](test-vm.md): four nodes on one machine, where AF_XDP and Soft-RoCE run too.
- [CloudLab](cloudlab.md): a cluster on real hardware.
- [Communication primitives and routines](../programming-model/communication.md): the calls the two processes used.
- [Examples](../examples.md): every program with its command line.
