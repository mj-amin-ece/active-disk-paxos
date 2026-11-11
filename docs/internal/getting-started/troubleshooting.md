# Troubleshooting

!!! info "Source of truth"
    [`include/utils/error.h`](https://github.com/swystems/commpass/blob/main/include/utils/error.h)
    (the codes, each with when it is thrown and what to do).
    The messages are quoted from their throw sites:
    `src/system/nic/network_interface.cpp`, `include/net/socket.h`, `src/system/peer_list.cpp`,
    `src/discovery/round.cpp`, `src/xdp/attach_mode.cpp`, `src/xdp/compiler.cpp`,
    `src/backends/registry.cpp`, `src/backends/afxdp/backend.cpp` and `src/commpass.cpp`.

The failures a first run meets, each with what is printed, why, and what to do.
The [exception map](../internals/exceptions.md) lists every error of the library.

## Reading a library error

Every failure of the library is an exception with a class, a code and a message.
Every top-level program under `examples/` catches it at the top of `main` and prints one line:

```
fatal: no-interface: no interface is named nosuch-if0
```

The word after `fatal:` is the code, here `no-interface`, and the rest is the message.
The code is the stable part.
Its entry in the exception map says when it is thrown and what to do:
[`no-interface`](../internals/exceptions.md#code-no-interface).

A program that does not catch the exception is ended by the C++ runtime.
The runtime prints the class and the message, without the code:

```
terminate called after throwing an instance of 'commpass::EnvironmentError'
  what():  Failed to bind socket
```

The short programs under `examples/clean/` end that way, and so does a program of your own until it catches the error.
Search the exception map for the message to find the code: the map quotes the message of every throw site.
A program prints the code when it catches `commpass::Error` as
[`examples/cron.cpp`](https://github.com/swystems/commpass/blob/main/examples/cron.cpp) does.
The sections below show the line an example prints.

## The interface does not exist

`./build/debug/examples/discover nosuch-if0` prints:

```
fatal: no-interface: no interface is named nosuch-if0
```

**Cause.** The first argument of `init` names no interface of this host: `EnvironmentError` (`no-interface`).

**Fix.** `ip -br link` lists the names.
Pick one that is up and has an IPv4 address.

## The port is taken

```
fatal: socket-setup: Failed to bind socket
```

**Cause.** Another process on this host holds the UDP port this one binds: `EnvironmentError` (`socket-setup`).
The port is `Options::port`, 13254 by default.
The holder is usually an earlier run that is still alive, or a second process given the same port.

**Fix.** `ss -lunp` lists the UDP sockets of the host with their processes.
Stop the holder, or give each process of the host its own port and name it in the peer list as `name=ip:port`
([Two processes on one host](two-processes.md)).

## Discovery never completes

The process prints nothing and stays in `init`.
By default `init` waits for every listed peer, without a limit.

**Cause.** One of three:

- A listed peer is not running, or it ended with an error of its own.
- A firewall drops the UDP datagrams between two nodes.
  Discovery sends from, and to, the port of each process.
- The nodes were not given the same peer list.
  A list with an entry that no process runs makes its node wait for that entry.

A list that differs is often refused with one of two errors.
The first is `ConfigError` (`peer-list-without-self`): no entry has this process's address and port.
The usual cause is an entry for this process without its `:port`.
The second is `ConfigError` (`peer-list-mismatch`): a peer was started with another list.

```
no peer-list entry matches this process (127.0.0.1:14411): the cluster cannot converge; name this process's ip[:port] in the list
```

```
peer c1 (127.0.0.1:14412) numbers itself 2 but this node's peer list puts it at 1: the two lists differ (the same list, self included, must be given to every node)
```

**Fix.** Give every node the same list, this node included, and start every listed process.
Allow UDP on the processes' ports between the nodes.
To get an error in place of the silent wait, set `Options::bootstrap_timeout`.
`init` then throws `EnvironmentError` (`peer-unreachable`) and names the peers that never answered:

```
Bootstrap timed out after <n> ms: still missing <name>(<ip>:<port>)
```

With `Options::log_level` at `LogLevel::DEBUG`, the round also logs the missing peers at every re-send.
[Lifecycle → Discovery](../programming-model/lifecycle.md#discovery) describes the round.

## AF_XDP without the privilege

```
fatal: xdp-attach: Permission denied while inserting XDP programs. Please run as root.
```

**Cause.** The program asked for the AF_XDP backend, which attaches an XDP program.
That needs `CAP_NET_ADMIN` with `CAP_BPF` or `CAP_SYS_ADMIN`: `EnvironmentError` (`xdp-attach`).

**Fix.** Run as root, or ask for `udp`.
A program that names no backend runs without the privilege: the library then chooses UDP or RDMA.

A kernel-side routine needs the same privilege.
Without it the registration throws `ConfigError` (`plane-unsupported`):

```
Kernel-side routines attach XDP programs: this process lacks CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN (run as root, or without kernel-side routines)
```

## A second process on one host with AF_XDP

```
[WARNING] AF_XDP: this node and <name> share host <ip> without steered, disjoint queue sets (...): one process per queue set, so the cluster cannot address AF_XDP
fatal: backend-unavailable: The AF_XDP backend is not usable by every node of the cluster (the registered backends: RDMA, AF_XDP, UDP, IO_URING). Leave Options::backend unset to let commpass choose the best one.
```

**Cause.** An AF_XDP socket owns the receive queue it is bound to.
Two processes on one host can both use AF_XDP only when the NIC steers each one's port to its own queues.
Otherwise a program that asked for AF_XDP is refused after discovery: `ConfigError` (`backend-unavailable`).
The warning before it names the other process and the two queue sets.
A program that names no backend prints the warning alone and runs on another backend.

**Fix.** Run one process per host on AF_XDP, or use UDP for several.
On a NIC that steers, give each process its own queue in `SystemConfiguration::queues`
([Backends → The queue set](../internals/backends.md#queue-set)).

A backend that a program registered itself may declare one process per host.
When `Options::backend` names it, `init` refuses a peer list with two entries on one host.
The error is `ConfigError` (`one-process-per-host`): "`<name>` supports one process per host: the socket owns the interface queue".
None of the three shipped backends declares it.

## RDMA without a device

```
fatal: backend-unavailable: The RDMA backend is not usable by every node of the cluster (the registered backends: RDMA, AF_XDP, UDP, IO_URING). Leave Options::backend unset to let commpass choose the best one.
```

**Cause.** The program asked for RDMA and one node's interface has no RDMA device behind it:
`ConfigError` (`backend-unavailable`).
The error comes after discovery, because the choice reads every node's record.
The examples register the io_uring backend as well, which is why the list names `IO_URING`.

**Fix.** `./build/debug/examples/discover <interface>` prints `RDMA: supported` or `RDMA: not supported` for the interface.
`ibv_devinfo` lists the host's RDMA devices.
Name the interface that carries the device, or leave the backend unset.
The [test VM](test-vm.md) provides Soft-RoCE.

## A kernel-side routine on a node without clang

```
receive_kernel: clang is not installed (No such file or directory) and the kernel-side routine's program <key>.o is not in the store at <dir>: install clang, or compile the source kept at <dir>/missing/<key>.c elsewhere (...) and place the object, or use the routine's user-space twin; the user-space twin receive needs no compiler
```

**Cause.** A kernel-side routine is a program that clang compiles when the routine is first registered.
The object is then kept in a store.
The store is the directory `COMMPASS_XDP_CACHE` names, or `commpass/xdp` under the user's cache directory, `~/.cache` by default.
This node has no clang and its store lacks the program: `ConfigError` (`compiler-missing`).

**Fix.** Install clang on the node.
Without it, use the user-space routine the message names: `receive` for `receive_kernel`.
[XDP code generation](../internals/xdp-codegen.md) describes the compiler and the store.

## clang cannot find `gnu/stubs-32.h`

```
clang rejected the generated program (status 1):
...
.../gnu/stubs.h:7:11: fatal error: 'gnu/stubs-32.h' file not found
```

**Cause.** The generated program of a kernel-side routine includes `<string.h>`.
Under clang's BPF target that header asks for the 32-bit stubs of the C library.
Debian and Ubuntu ship them in a separate package.
The error is `EnvironmentError` (`xdp-compile`), at the first kernel-side routine and not at the build.
The library's own BPF programs do not include the header.

**Fix.** `sudo apt install gcc-multilib` on Debian and Ubuntu.
[Installation](installation.md) lists it with the other packages.
