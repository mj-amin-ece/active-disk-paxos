# Exception map

!!! info "Generated"
    This page is generated from the doc comments of the codes in `include/utils/error.h`
    and the census of the throw sites:
    `python3 analysis/exceptions/census.py --generate > docs/internal/internals/exceptions.md`.
    The pre-commit hook `exception-map` (`analysis/exceptions/check_map.py`) regenerates
    it and fails on a difference. Edit the comments and the sites, never this page.

!!! info "Source of truth"
    `include/utils/error.h` (the codes and their `///<` comments), every
    `throw` under `include/` and `src/` (the census), and
    `analysis/exceptions/conditions.md` (the counted conditions).

Every throw of the library carries a class and a code from
`include/utils/error.h`. The three classes are:

- `commpass::ConfigError`: the configuration of the caller cannot be honoured on this host.
- `commpass::EnvironmentError`: the operating system or a device refused something.
- `commpass::LogicError`: a method was called where the programming model forbids it, or a
  library invariant failed.

All three are a `commpass::Error`, which is a `std::runtime_error`. There is one code per kind
of cause, not per site. Each code below says **when** it is thrown and what to **do**, then
lists the files that throw it with the message each site gives.

Match on `code()` (an `ErrorCode`, printable with `to_string`), never on the message: the
message is a sentence for a human. A bare `throw;` re-raises one of these and is not listed.
The conditions the loop meets and survives do not throw. A refused send, an errored completion
and a datagram from a stranger are counted, and the last section lists the counters.

## Configuration errors (`ConfigError`)

The caller asked for something this host or this cluster cannot do.

### `udp-multicast-group` {#code-udp-multicast-group}

**When:** `Options::udp_multicast_group` is not a multicast address, or the interface refused to join it.

**Do:** pick an address in 224.0.0.0/4 (239.255.0.0/16 for a site) and check the interface's MULTICAST flag.

- `src/backends/udp/backend.cpp`: `udp_multicast_group {} on {}: {}`
- `src/commpass.cpp`: `udp_multicast_group {} is not a multicast address (224.0.0.0/4)`

### `unknown-backend` {#code-unknown-backend}

**When:** no backend is registered for the kind Options named.

**Do:** name a kind of `backends::Kind`.

- `src/backends/registry.cpp`: `no backend is registered for kind {}`

### `backend-unavailable` {#code-backend-unavailable}

**When:** the backend asked for is not usable by every node, or no backend is.

**Do:** let the registry choose, or fix the node that lacks it.

- `src/backends/registry.cpp`: `The {} backend is not usable by every node of the cluster (the registered backends: {}). Leave Options::backend unset to let commpass choose the best one.`
- `src/backends/registry.cpp`: `No backend is usable by every node of the cluster`

### `one-process-per-host` {#code-one-process-per-host}

**When:** the peer list puts two processes on one host, and the backend asked for serves one process per host (a registered backend may declare it; no built-in one does).

**Do:** one process per host on that backend.

- `src/commpass.cpp`: `{} supports one process per host: the socket owns the interface queue`

### `peer-list-without-self` {#code-peer-list-without-self}

**When:** no peer-list entry names this process.

**Do:** list this node's address.

- `src/system/peer_list.cpp`: `no peer-list entry matches this process ({}:{}): the cluster cannot converge; name this process's ip[:port] in the list`
- `src/system/peer_list.cpp`: `self_position: no entry of the peer list names this process`

### `peer-list-mismatch` {#code-peer-list-mismatch}

**When:** a peer's record numbers itself at another position than this node's list gives it.

**Do:** give every node the same list.

- `src/discovery/bootstrap.cpp`: `peer {} ({}:{}) numbers itself {} but this node's peer list puts it at {}: the two lists differ (the same list, self included, must be given to every node)`

### `peer-record` {#code-peer-record}

**When:** a peer's discovery record this binary cannot read: another OOB_VERSION or a malformed capability blob.

**Do:** deploy one tree on every node.

- `src/backends/afxdp/backend.cpp`: `AF_XDP capability blob: expected {} bytes, got {}`
- `src/backends/rdma/backend.cpp`: `RDMA: {}'s arena geometry differs from this node's ({}): every node's arena has the layout a one-sided write lands on (Options::arena, the same on every node)`
- `src/backends/rdma/backend.cpp`: `RDMA capability blob: expected {} bytes, got {}`
- `src/system/record.cpp`: `DiscoveryRecord: the capability blobs exceed the {}-byte area ({} bytes)`
- `src/system/record.cpp`: `DiscoveryRecord: more than 255 capability blobs`
- `src/system/record.cpp`: `DiscoveryRecord: a capability blob is longer than 255 bytes`
- `src/system/record.cpp`: `DiscoveryRecord: version {}, this binary speaks {}`
- `src/system/record.cpp`: `DiscoveryRecord: {} capability blobs announced, blob {} has no header`
- `src/system/record.cpp`: `DiscoveryRecord: a capability blob of {} bytes runs past the record`

### `invalid-option` {#code-invalid-option}

**When:** an Options field outside its domain (port 0, a policy outside the enum, a UMEM frame count that is not a power of two).

**Do:** the field's doc gives the domain.

- `include/utils/policy.h`: `Invalid policy`
- `src/backends/afxdp/backend.cpp`: `AF_XDP: a slot of {} bytes exceeds the UMEM frame of {} bytes (Options::arena.slot_bytes)`
- `src/backends/afxdp/umem.cpp`: `UMEM slot count must be a power of two >= `, then values built at the site
- `src/backends/rdma/backend.cpp`: `RDMA: Options::arena.{} of {} does not fit the record's 16 bits`
- `src/commpass.cpp`: `invalid Options::port 0: expected a port in 1-65535`
- `src/system/system.cpp`: `the interface name is empty: name the interface this node runs on (\"lo\" for a single node)`

### `invalid-address` {#code-invalid-address}

**When:** an address string that is not an IPv4 address, an Ethernet address, an RDMA address or a `name=ip[:port]` entry, or a duplicate entry.

**Do:** fix the string.

- `src/net/address/ip_address.cpp`: `Invalid IP address`
- `src/net/address/mac_address.cpp`: `Invalid Ethernet address` (2 sites)
- `src/net/address/rdma_address.cpp`: `Invalid address`
- `src/system/peer_list.cpp`: `invalid peer address \"`, then values built at the site
- `src/system/peer_list.cpp`: `duplicate peer address \"`, then values built at the site

### `slot-exceeds-mtu` {#code-slot-exceeds-mtu}

**When:** `Options::arena.slot_bytes` is above the interface's MTU on UDP or AF_XDP, where a frame cannot exceed it.

**Do:** a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU.

- `src/backends/afxdp/backend.cpp`: `AF_XDP: a slot of {} bytes exceeds the MTU of {} ({} bytes): a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU`
- `src/backends/udp/backend.cpp`: `UDP: a slot of {} bytes exceeds the MTU of {} ({} bytes): a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU`

### `payload-too-large` {#code-payload-too-large}

**When:** a payload above what the backend carries in one packet: the slot, the UMEM frame, the UD MTU.

**Do:** a smaller payload type.

- `include/backends/afxdp/umem.h`: `Requested buffer size is larger than the frame size`
- `include/backends/payload_limit.h`: `payload of {} bytes exceeds the {}-byte limit of {}`
- `src/backends/rdma/multicast.cpp`: `Multicast frame exceeds the UD MTU: {} bytes (the eight-byte frame header and the payload), limit {}`
- `src/backends/rdma/read_channel.cpp`: `Passive read larger than the destination slot`
- `src/runtime/registers/engine.cpp`: `register cas payload exceeds the packet budget (max {}-byte values)`

### `payload-tag-collision` {#code-payload-tag-collision}

**When:** two payload types whose names hash to one frame tag on one instance.

**Do:** specialise meta::payload_tag for one.

- `include/runtime/actions/routine_table.h`: `payload types {} and {} share the tag {:#06x}: specialise meta::payload_tag for one of them`

### `register-tag-collision` {#code-register-tag-collision}

**When:** two register names whose hashes collide on one instance.

**Do:** rename one.

- `src/runtime/registers/engine.cpp`: `registers {} and {} share the id {:#06x}: rename one of them`

### `register-mismatch` {#code-register-mismatch}

**When:** a replica holds a register of another size or plane under the id a batch named.

**Do:** create the register identically on every node.

- `src/runtime/registers/engine.cpp`: `register {}: the replica at position {} holds {} bytes on the {} plane, this node asked for {} bytes on the {} plane`

### `register-config` {#code-register-config}

**When:** a register this cluster cannot host: more than 64 members, no replica, a value size outside 1..1024, a duplicate name, a one-sided register the plane cannot serve. Also a retransmission option out of its range.

**Do:** the message names the rule.

- `src/runtime/registers/engine.cpp`: `register {}: retransmit is {} ms: the ceiling of the resend interval must be positive`
- `src/runtime/registers/engine.cpp`: `register {}: retransmit_floor is {} us: the floor of the resend interval must be positive`
- `src/runtime/registers/engine.cpp`: `register {}: give_up_after ({}) ceilings of retransmit ({} ms) overflow the engine's clock, which counts nanoseconds`
- `src/runtime/registers/engine.cpp`: `register {}: retransmit_floor ({} us) is above retransmit ({} ms): the floor of the resend interval is at most its ceiling`
- `src/runtime/registers/engine.cpp`: `the registers support at most {} members`
- `src/runtime/registers/engine.cpp`: `a register needs at least one replica in the cluster`
- `src/runtime/registers/engine.cpp`: `register value size unsupported: `, then values built at the site
- `src/runtime/registers/engine.cpp`: `register already exists: `, then values built at the site

### `plane-unsupported` {#code-plane-unsupported}

**When:** the operation needs a plane this backend (or this instance: a single node has no backend) does not have: one-sided atomics, passive writes, kernel-side routines, hardware multicast.

**Do:** ask `one_sided_supported()` / `is_kernel_action_supported()` first.

- `src/backends/rdma/backend.cpp`: `One-sided atomics not supported`
- `src/backends/rdma/multicast.cpp`: `Multicast needs the cluster interface's port to be an active Ethernet (RoCE) port; port {} is {}{}: native-IB groups (SA join) are not implemented`
- `src/backends/rdma/read_channel.cpp`: `One-sided atomics not supported`
- `src/backends/xdp_offload.cpp`: `the XDP offload cannot take a {} routine`
- `src/backends/xdp_offload.cpp`: `the XDP offload cannot take a Quorum routine`
- `src/commpass.cpp`: `Backend not initialized` (2 sites)
- `src/commpass.cpp`: `the {} backend has no remote memory (passive slots)`
- `src/commpass.cpp`: `the {} backend has no one-sided plane`
- `src/commpass.cpp`: `Kernel-side routines attach XDP programs: this process lacks CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN (run as root, or without kernel-side routines)`
- `src/commpass.cpp`: `Kernel-side routines are not supported on the current backend or interface`
- `src/runtime/registers/engine.cpp`: `register one-sided plane unsupported: `, then values built at the site

### `kernel-routine-shape` {#code-kernel-routine-shape}

**When:** a kernel-side routine whose update reads packet fields it cannot have (timeout_kernel's expiry).

**Do:** an update over the state alone.

- `src/commpass.cpp`: `timeout_kernel expiry updates cannot reference packet fields (the timer callback has no packet)`

### `compiler-missing` {#code-compiler-missing}

**When:** a kernel-side routine whose program is not in the store, or is not an ELF there, on a node without clang.

**Do:** install clang, or use the routine's user-space twin. The source the refusal names is kept under the store's `missing/` with this node's port, position and peers: compile it elsewhere and place the object.

- `src/commpass.cpp`: `{}: {}; the user-space twin {} needs no compiler`
- `src/xdp/compiler.cpp`: `{} is not installed ({})`
- `src/xdp/compiler.cpp`: built by `missing_message`

### `config-after-run` {#code-config-after-run}

**When:** `config_options` after `run()`: the configuration is applied in run()'s prologue.

**Do:** call it between init and run.

- `src/commpass.cpp`: `config_options after run(): the configuration is applied in run()'s prologue (call it between init and run)`

### `queues` {#code-queues}

**When:** a queue the NIC lacks, two queues with flow steering (one flow goes to one queue), or a proper subset without it (a subset misses flows). The queue set is fixed at init, so a list that differs from init's is refused too.

**Do:** one entry, set at init.

- `include/backends/afxdp/queue_set.h`: `queue {} is not on the NIC ({} RX queue(s); a set names queues below {})`
- `include/backends/afxdp/queue_set.h`: `{} RX queues and no flow steering: a set names at most {} queues, and sockets on {} of them would miss the flows RSS places on the rest; reduce the channels (ethtool -L) or steer`
- `include/backends/afxdp/queue_set.h`: `queues {} on a NIC that steers: one flow goes to one queue, so the port's rule can send it to one of them only; name one queue, or none for queue 0`
- `include/backends/afxdp/queue_set.h`: `queues {} on a NIC with {} RX queues and no flow steering: a subset misses flows (RSS places them on every queue); name every queue, or none for all of them`
- `src/backends/afxdp/backend.cpp`: `AF_XDP: {} takes ntuple rules but refused the one steering port {} to queue {}: the set {} cannot be honoured`
- `src/commpass.cpp`: `queue {} is not on {} ({} RX queue(s))`
- `src/commpass.cpp`: `queues is fixed at init (the backend bound its queue there): give config_options the queues init had`

### `isolation-in-use` {#code-isolation-in-use}

**When:** a second instance of this process asked for isolation while another holds the cgroup: one cgroup per process is the kernel's model.

**Do:** one instance per process asks for isolation; the others run with IsolationLevel::NONE.

- `src/system/cpu/placement.cpp`: `another instance of this process holds the isolation: one instance per process asks for it, the others run with IsolationLevel::NONE`

### `capacity` {#code-capacity}

**When:** a pool the caller configured is exhausted: the UMEM frames, the arena's slots, the dispatcher's program slots, the redirect sockets.

**Do:** fewer in flight, or a larger pool where an Option sizes it.

- `include/backends/afxdp/umem.h`: `UMEM frame pool exhausted`
- `include/mem/buffered_arena.h`: `No available buffer`
- `src/backends/afxdp/socket.cpp`: `UMEM frame pool exhausted`
- `src/backends/udp/backend.cpp`: `UDP: every receive slot is held (the arena's receive pool of {} slots): drop a net::Held, or a larger Options::arena.receive_slots`
- `src/xdp/programs/dispatcher.cpp`: `No more program slots available` (2 sites)

### `dsl-field` {#code-dsl-field}

**When:** a kernel-side expression names a field of another type, or past the payload or the state.

**Do:** name members of the payload type, or of the one State the routine reads.

- `include/meta/expression.h`: `{}: past the state's size ({} bytes)`
- `include/meta/expression.h`: `{}: not the payload (tag {}) nor the state`
- `include/meta/expression.h`: `{}: past the payload's size ({} bytes)`

## Environment errors (`EnvironmentError`)

The operating system or a device refused something the library needs.

### `cgroup-write` {#code-cgroup-write}

**When:** a cgroup could not be created, read or written, or a cpuset write did not take effect.

**Do:** run as root with cgroup v2 mounted, or isolation NONE.

- `src/system/cpu/cgroup.cpp`: `Failed to initialize libcgroup`
- `src/system/cpu/cgroup.cpp`: `Failed to create cgroup`
- `src/system/cpu/cgroup.cpp`: `Failed to get cgroup`
- `src/system/cpu/cgroup.cpp`: `Failed to get cpuset controller`
- `src/system/cpu/cgroup.cpp`: `Failed to add cpuset controller`
- `src/system/cpu/cgroup.cpp`: `Failed to create cgroup {}: {}`
- `src/system/cpu/cgroup.cpp`: `Failed to attach task to cgroup`
- `src/system/cpu/cgroup.cpp`: `cgroup {}: cpuset.cpus = {}: {}`
- `src/system/cpu/cgroup.cpp`: `cgroup {}: cpuset.cpus = {}: modify failed: {}`
- `src/system/cpu/cgroup.cpp`: `cgroup {}: cpuset.cpus = {} was accepted but cpuset.cpus.effective is '{}'`
- `src/system/cpu/cgroup.cpp`: `cgroup {}: cannot re-read the cgroup`
- `src/system/cpu/cgroup.cpp`: `cgroup {}: cannot read cpuset.cpus.effective`

### `too-few-cores` {#code-too-few-cores}

**When:** `HIGH_PERFORMANCE` on a host with fewer than four cores: every sibling cgroup of the root is moved off the instance's cores and three must remain.

**Do:** `BALANCED`, or a larger host.

- `src/system/cpu/placement.cpp`: `HIGH_PERFORMANCE needs a host with {} cores or more ({} here): every sibling cgroup of the root is moved off the instance's cores (BALANCED moves user.slice only)`

### `interrupt` {#code-interrupt}

**When:** a NIC interrupt's affinity could not be read or written (`/proc/irq/<n>/smp_affinity_list`: no root, a vector the kernel manages).

**Do:** run as root, or leave `queues` empty.

- `src/system/nic/queue_interrupt.cpp`: `interrupt {}: {} cannot be read`
- `src/system/nic/queue_interrupt.cpp`: `interrupt {}: writing {} to {} was refused (no root, or a vector the kernel manages)`

### `isolation` {#code-isolation}

**When:** the host cannot give the cores asked for: not enough cores, no boot-isolated cores for REQUIRE, an affinity call refused.

**Do:** isolation NONE or BALANCED, or boot with isolcpus.

- `src/system/cpu/cpu.cpp`: `Failed to set thread affinity: {}`
- `src/system/cpu/cpu.cpp`: `Failed to get thread affinity`
- `src/system/cpu/topology.cpp`: `the host's CPUs cannot be read ({})`
- `src/system/cpu/topology.cpp`: `kernel_isolated_cores=REQUIRE but no boot-isolated cores exist (/sys/devices/system/cpu/isolated is empty)`
- `src/system/cpu/topology.cpp`: `no core qualifies on a host of {} CPU(s)`
- `src/system/cpu/topology.cpp`: `cores is empty: name the cores, or leave it empty for the choice by topology`
- `src/system/cpu/topology.cpp`: `core {} is named twice`
- `src/system/cpu/topology.cpp`: `core {} is not online on this host (online: {})`
- `src/system/cpu/topology.cpp`: `core {} is boot-isolated (isolcpus=) and kernel_isolated_cores is IGNORE: the operator reserved it (PREFER adopts it)`

### `xdp-compile` {#code-xdp-compile}

**When:** clang rejected a generated program or could not be run.

**Do:** install clang; the message quotes the program.

- `src/xdp/compiler.cpp`: `waitpid({}) failed: {}`
- `src/xdp/compiler.cpp`: `pipe() failed: {}`
- `src/xdp/compiler.cpp`: `cannot run {}: {}`
- `src/xdp/compiler.cpp`: `clang is not installed (clang --version failed)`
- `src/xdp/compiler.cpp`: `the XDP cache directory {} cannot be made: {}`
- `src/xdp/compiler.cpp`: `the generated program cannot be written to {} (is the cache directory writable?)`
- `src/xdp/compiler.cpp`: `clang rejected the generated program (status {}):\n{}\n{}`
- `src/xdp/compiler.cpp`: `the compiled program cannot be placed in the cache at {}: {}`
- `src/xdp/compiler.cpp`: `the store at {} cannot be searched: {}`

### `xdp-attach` {#code-xdp-attach}

**When:** the kernel refused the XDP link, or the process lacks the privilege.

**Do:** run as root on an interface with XDP support.

- `src/xdp/attach_mode.cpp`: `Permission denied while inserting XDP programs. Please run as root.`
- `src/xdp/attach_mode.cpp`: `Permission denied`
- `src/xdp/attach_mode.cpp`: built by `busy_interface_message`
- `src/xdp/programs/dispatcher.cpp`: built by `busy_interface_message`
- `src/xdp/programs/dispatcher.cpp`: `Failed to attach the XDP program to ifindex {} in mode {}: {}`

### `xdp-setup` {#code-xdp-setup}

**When:** a BPF object, map or UMEM could not be created, loaded or pinned, or the interface has no XDP.

**Do:** the kernel log usually says why; check libbpf's version.

- `src/backends/afxdp/umem.cpp`: `AF_XDP: xsk_umem__create failed: {}`
- `src/backends/afxdp/umem.cpp`: `Buffer is not page aligned during creation`
- `src/mem/state_memory.cpp`: `Failed to map the state's BPF map over the state memory: {}`
- `src/xdp/operations.cpp`: `Failed to find map`
- `src/xdp/operations.cpp`: `Failed to reuse map`
- `src/xdp/operations.cpp`: `Failed to create map`
- `src/xdp/operations.cpp`: `Failed to pin map {} at {}: {}`
- `src/xdp/programs/dispatcher.cpp`: `dispatcher: the used word cannot be read: {}`
- `src/xdp/programs/dispatcher.cpp`: `dispatcher: the used word cannot be written for slot {}: {}`
- `src/xdp/programs/dispatcher.cpp`: `Interface does not support XDP`
- `src/xdp/programs/dispatcher.cpp`: `Failed to load BPF dispatcher object`
- `src/xdp/programs/dispatcher.cpp`: `dispatcher: the embedded object has no data section for the used word`
- `src/xdp/programs/program.cpp`: `the BPF object of '{}' does not open: {}`
- `src/xdp/programs/program.cpp`: `BPF program '{}' not found in the object`
- `src/xdp/programs/subprogram.cpp`: `Failed to attach program to dispatcher` (2 sites)
- `src/xdp/programs/subprogram.cpp`: `Failed to load BPF subprogram object`
- `src/xdp/programs/subprogs/quorum.cpp`: `the quorum program has no quorum_map`
- `src/xdp/programs/subprogs/quorum.cpp`: `the quorum map is not loaded yet: the handle is usable once the registration attached the program`
- `src/xdp/programs/subprogs/quorum.cpp`: `the quorum map could not be mapped: {}`
- `src/xdp/programs/subprogs/socket_redirect.cpp`: `redirect: the embedded object has no read-only data for the port`
- `src/xdp/programs/subprogs/socket_redirect.cpp`: `redirect: the port {} cannot be set in the program: {}`
- `src/xdp/programs/subprogs/timeout.cpp`: `the timeout program has no arm program`
- `src/xdp/programs/subprogs/timeout.cpp`: `the kernel timer could not be armed at registration: {}`
- `src/xdp/programs/subprogs/timeout.cpp`: `the kernel timer could not be armed at registration: the arm program returned {}`

### `interface-query` {#code-interface-query}

**When:** an ioctl or ethtool query on the interface was refused (its MTU, features, strings, ntuple).

**Do:** run as root; check the driver supports the query.

- `src/system/nic/network_interface.cpp`: `{}: cannot read the count of ethtool feature strings: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot read the ethtool feature strings: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot read the ethtool feature bitmap: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot add the ntuple rule: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot remove the ntuple rule at {}: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot count the ntuple rules: {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot read the MTU: {}`
- `src/system/nic/network_interface.cpp`: `{}: the ethtool feature {} is not available on this interface, so it cannot be set`
- `src/system/nic/network_interface.cpp`: `{}: cannot set the ethtool feature {}: {}`

### `no-interface` {#code-no-interface}

**When:** no usable network interface, or none with the name, index or address given.

**Do:** name an interface that is up and has an IPv4 address.

- `include/system/nic/network_interface.h`: `No IP addresses`
- `src/system/nic/network_interface.cpp`: `no interface is named {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot list the addresses of the host: {}`
- `src/system/nic/network_interface.cpp`: `Cannot get name of remote interface`
- `src/system/nic/network_interface.cpp`: `interface index {}: cannot find the interface's name: {}`
- `src/system/nic/network_interface.cpp`: `interface index {}: an index is a positive number`
- `src/system/system.cpp`: `No active network interface` (2 sites)
- `src/system/system.cpp`: `Invalid active network interface index` (2 sites)

### `no-rdma-port` {#code-no-rdma-port}

**When:** the interface has no RDMA port behind it.

**Do:** an RDMA-capable interface, or another backend.

- `include/system/nic/network_interface.h`: `No RDMA ports`
- `include/system/nic/network_interface.h`: `The RDMA port advertises no GID`
- `src/backends/rdma/read_channel.cpp`: `The RDMA port advertises no GID`

### `host-query` {#code-host-query}

**When:** the kernel version or another host fact could not be read.

**Do:** an unusual host; the message names the call.

- `src/system/kernel.cpp`: `Failed to get kernel version`

### `socket-setup` {#code-socket-setup}

**When:** a socket could not be created, duplicated, bound, bound to the device or given an option.

**Do:** the port may be taken (another process on this host?), the device may not exist.

- `include/net/socket.h`: `Failed to create socket`
- `include/net/socket.h`: `Failed to duplicate socket`
- `include/net/socket.h`: `Failed to bind socket`
- `include/net/socket.h`: `Failed to bind socket to device: no interface has index {}`
- `include/net/socket.h`: `Failed to bind socket to device`
- `include/net/socket.h`: `Failed to set broadcast option`
- `include/net/socket.h`: `Failed to join the multicast group {} on interface {}: {}`
- `include/net/socket.h`: `Failed to leave the multicast group {} on interface {}: {}`
- `include/net/socket.h`: `Failed to set the multicast interface {}: {}`
- `include/net/socket.h`: `Failed to set the multicast loop: {}`
- `include/net/socket.h`: `Failed to set the multicast TTL: {}`
- `include/net/socket.h`: `Failed to set socket receive timeout`
- `include/net/socket.h`: `Failed to set socket receive buffer`
- `include/net/socket.h`: `Failed to set socket send buffer`
- `include/net/socket.h`: `Failed to read back socket buffer size`
- `src/backends/afxdp/backend.cpp`: `AF_XDP: the readiness set over {} sockets could not be created: {}`
- `src/backends/afxdp/backend.cpp`: `AF_XDP: the socket of queue {} could not join the readiness set: {}`
- `src/backends/afxdp/socket.cpp`: `AF_XDP: the socket on queue {} of {} could not be created: {}`
- `src/backends/afxdp/socket.cpp`: `Failed to update the XSK map (xsk_socket__update_xskmap)`
- `src/backends/afxdp/socket.cpp`: `Failed to set broadcast option`

### `socket-io` {#code-socket-io}

**When:** a send or receive syscall failed in a way the loop cannot recover from (EBADF, ENOTSOCK, EFAULT), or discovery's datagrams could not be sent or received.

**Do:** the socket was closed under the library; restart the instance.

- `src/backends/afxdp/socket.cpp`: `Failed to complete tx`
- `src/backends/afxdp/socket.cpp`: `AF_XDP: the fill ring's wake-up failed: {}`
- `src/backends/afxdp/socket.cpp`: `AF_XDP: XDP_STATISTICS failed: {}`
- `src/backends/udp/backend.cpp`: `UDP: sendto to {}:{} failed: {}`
- `src/backends/udp/backend.cpp`: `UDP: recvmmsg failed: {}`
- `src/discovery/round.cpp`: `Failed to receive data: `, then values built at the site
- `src/discovery/round.cpp`: `Failed to send data` (2 sites)

### `verbs-setup` {#code-verbs-setup}

**When:** a verbs object could not be created or moved to its state: device, protection domain, region, channel, queue, pair, address handle, multicast group.

**Do:** check the device (`ibv_devinfo`), its link, and that the port is up.

- `include/backends/rdma/ibutils.h`: `Failed to get device list`
- `include/backends/rdma/ibutils.h`: `RDMA device {} not found`
- `include/backends/rdma/ibutils.h`: `RDMA device {} could not be opened`
- `src/backends/rdma/completion_queue.cpp`: `Failed to create completion queue`
- `src/backends/rdma/context/base_context.cpp`: `Failed to open device`
- `src/backends/rdma/context/base_context.cpp`: `Failed to allocate protection domain`
- `src/backends/rdma/context/base_context.cpp`: `Failed to register memory region`
- `src/backends/rdma/context/base_context.cpp`: `Failed to register the passive memory region`
- `src/backends/rdma/context/base_context.cpp`: `Failed to create completion event channel`
- `src/backends/rdma/context/base_context.cpp`: `Failed to register the atomic word region`
- `src/backends/rdma/context/uc_context.cpp`: `Failed to create shared receive queue`
- `src/backends/rdma/context/ud_context.cpp`: `Failed to create address handle: {}`
- `src/backends/rdma/multicast.cpp`: `Multicast: cannot query port {}`
- `src/backends/rdma/multicast.cpp`: `Failed to attach the multicast group`
- `src/backends/rdma/multicast.cpp`: `Failed to create the multicast address handle`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to create the RC queue pair`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to modify RC queue pair to INIT`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to modify RC queue pair to RTR: rc=`, then values built at the site
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to modify RC queue pair to RTS: rc=`, then values built at the site
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to create the UC queue pair`
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to create the UC queue pair on the shared receive queue`
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to modify queue pair to INIT`
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to modify queue pair to RTR: rc=`, then values built at the site
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to modify queue pair to RTS: rc=`, then values built at the site
- `src/backends/rdma/queue_pair/ud_queue_pair.cpp`: `Failed to create the UD queue pair`
- `src/backends/rdma/queue_pair/ud_queue_pair.cpp`: `Failed to modify queue pair to INIT state`
- `src/backends/rdma/queue_pair/ud_queue_pair.cpp`: `Failed to modify queue pair to RTR state`
- `src/backends/rdma/queue_pair/ud_queue_pair.cpp`: `Failed to modify queue pair to RTS state`

### `verbs-post` {#code-verbs-post}

**When:** a work request the device refused to post (a receive, a passive write, a one-sided operation).

**Do:** the queue is full or the pair is dead; a send is dropped and counted instead.

- `src/backends/rdma/context/uc_context.cpp`: `Failed to post receive work request`
- `src/backends/rdma/context/uc_context.cpp`: `Failed to post write work request`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to post RDMA READ work request`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to post RDMA CAS work request`
- `src/backends/rdma/queue_pair/rc_queue_pair.cpp`: `Failed to post RDMA WRITE work request`
- `src/backends/rdma/queue_pair/uc_queue_pair.cpp`: `Failed to post receive work request`
- `src/backends/rdma/queue_pair/ud_queue_pair.cpp`: `Failed to post receive work request`

### `verbs-poll` {#code-verbs-poll}

**When:** ibv_poll_cq, ibv_req_notify_cq or ibv_get_cq_event failed: the device is gone.

**Do:** restart the instance.

- `include/backends/rdma/completion_queue.h`: `Failed to poll completion queue`
- `src/backends/rdma/backend.cpp`: `Failed to poll completion queue` (2 sites)
- `src/backends/rdma/backend.cpp`: `ibv_req_notify_cq failed`
- `src/backends/rdma/backend.cpp`: `ibv_get_cq_event failed`

### `loop-descriptor` {#code-loop-descriptor}

**When:** the loop's eventfd could not be created or its ppoll failed.

**Do:** an unusual host; the message names the call.

- `src/runtime/loop.cpp`: `loop: eventfd failed`
- `src/runtime/loop.cpp`: `loop: ppoll failed`

### `allocation` {#code-allocation}

**When:** memory for a pool could not be allocated or aligned.

**Do:** a smaller pool.

- `src/backends/afxdp/umem.cpp`: `Failed to allocate buffer`
- `src/mem/buffered_arena.cpp`: `Failed to allocate buffer`
- `src/mem/state_memory.cpp`: `Failed to map state memory ({} bytes): {}`
- `src/system/nic/network_interface.cpp`: `{}: cannot allocate an ethtool request of {} bytes: {}`

### `atomic-byte-order` {#code-atomic-byte-order}

**When:** the RDMA device answered the atomic byte-order probe in neither order.

**Do:** this device cannot serve one-sided atomics; the message plane works.

- `src/backends/rdma/backend.cpp`: `one-sided atomics: a CAS of {:#018x} returned {:#018x}, neither host nor swapped byte order; refusing to run registers on this device`
- `src/backends/rdma/backend.cpp`: `one-sided atomics: the byte-order shim does not make CAS and READ agree on this device`

### `peer-unreachable` {#code-peer-unreachable}

**When:** a blocking operation needed a peer that is marked unreachable or whose completion failed: a one-sided verb, a passive read, a register batch past its quorum.

**Do:** the peer is down (crash-stop); a protocol reads `cluster().remote(p).reachable()`.

- `src/backends/rdma/backend.cpp`: `Passive read failed (remote unreachable or dead)`
- `src/backends/rdma/backend.cpp`: `One-sided atomic failed (remote unreachable or dead)`
- `src/discovery/round.cpp`: built by `bootstrap_timeout_message`
- `src/runtime/registers/engine.cpp`: `register batch needs replica {} at position {}, which is unreachable`
- `src/runtime/registers/engine.cpp`: `register batch lost its quorum: only `, then values built at the site

## Logic errors (`LogicError`)

A method was called where the programming model forbids it.

### `off-loop-thread` {#code-off-loop-thread}

**When:** step(), run(), cron() or timeout() from a thread other than the loop's.

**Do:** those calls belong to the thread that runs or steps the loop.

- `src/runtime/loop.cpp`: built by `off_loop_thread_message` (2 sites)

### `reentrant-step` {#code-reentrant-step}

**When:** step() from inside a callback of the same loop (a routine, a timer, a posted task), a blocking register await included.

**Do:** use await_async there.

- `src/runtime/loop.cpp`: `loop: step() from inside a callback of this loop (an action, a timer or a posted task must not pump the loop; use the asynchronous form)`

### `stale-timer-handle` {#code-stale-timer-handle}

**When:** a default-constructed TimerHandle, which names no timer.

**Do:** keep the handle cron() or timeout() returned.

- `src/runtime/async/timer_handle.cpp`: `timer handle: a default-constructed handle names no timer (take the one cron() or timeout() returned)`

### `stale-quorum-handle` {#code-stale-quorum-handle}

**When:** a default-constructed QuorumHandle, which names no kernel-side quorum, or one whose quorum was removed.

**Do:** keep the handle quorum_kernel() returned; remove once.

- `src/xdp/quorum_handle.cpp`: `quorum handle: a default-constructed handle names no kernel-side quorum (take the one quorum_kernel() returned)`
- `src/xdp/quorum_handle.cpp`: `quorum handle: the quorum was removed (the handle is stale)`

### `stale-offload-handle` {#code-stale-offload-handle}

**When:** a kernel-side routine's handle that names no installed routine: default-constructed, or the routine was removed.

**Do:** keep the handle the registration returned; remove once.

- `include/backends/offload.h`: `offload handle: the handle names no installed kernel-side routine (default-constructed, or the routine was removed)`
- `src/backends/xdp_offload.cpp`: `offload handle: slot {} holds no routine of generation {} (removed already, or the handle names none)`

### `taken-twice` {#code-taken-twice}

**When:** Frame::take on a frame already taken.

**Do:** take once, keep the Held.

- `include/net/frame.h`: `frame: taken twice (take once, keep the Held)`

### `frame-not-takable` {#code-frame-not-takable}

**When:** Frame::take on a frame nobody owns (built from a packet alone), or of a tag an ack re-sends (the re-send owns the frame).

**Do:** a receive on a tag without an ack, or a copy.

- `include/net/frame.h`: `frame: not takable (nobody owns its slot: a frame built from a packet alone)`
- `include/net/frame.h`: `frame: not takable (an ack re-sends the frames of this tag; register the receive on a tag without an ack, or copy)`

### `held-frame-sent` {#code-held-frame-sent}

**When:** a frame a routine holds (net::Held) handed to send. A held frame is read, not re-sent: its slot would go to the TX ring or a re-send request while the holder reads it.

**Do:** copy its payload into a packet of create_packet.

- `src/backends/afxdp/backend.cpp`: `AF_XDP: frame {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)`
- `src/backends/rdma/backend.cpp`: `RDMA: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)` (3 sites)
- `src/backends/udp/backend.cpp`: `UDP: receive slot {} is held by a routine: a held frame is read, not re-sent (copy its payload into a packet of create_packet)`

### `nested-wait` {#code-nested-wait}

**When:** a blocking one-sided verb or passive read from inside the completion handler, which runs inside another verb's wait.

**Do:** post from a handler, do not block.

- `src/backends/rdma/backend.cpp`: `RDMA: a blocking one-sided verb or passive read from inside a completion handler, which runs inside another verb's wait (the backend has one await state: post from a handler, do not block)`

### `unknown-position` {#code-unknown-position}

**When:** a position that is self, outside the cluster, not discovered, or not a peer of this channel.

**Do:** positions come from cluster().position(name) and the frames' sender().

- `include/backends/backend.h`: `backend: position {} is not a peer of this cluster (self is {}, the cluster has {})`
- `src/backends/rdma/read_channel.cpp`: `RDMA read channel does not know this peer`
- `src/system/cluster.cpp`: `cluster: no peer at position {} (the cluster has {})`
- `src/system/cluster.cpp`: `cluster: no peer named {}`
- `src/system/cluster.cpp`: `cluster: {}:{} is not a peer of this list`
- `src/system/cluster.cpp`: `cluster: no discovered peer at position {} (self is {}, the cluster has {})`
- `src/system/cluster.cpp`: `cluster: no discovered peer named {}`

### `foreign-buffer` {#code-foreign-buffer}

**When:** a packet that did not come from this backend's create_packet, or a receive buffer where a send buffer is required.

**Do:** create the packet with the backend that sends it.

- `src/backends/afxdp/backend.cpp`: `AF_XDP: the packet is not a frame of this backend's UMEM (create the packet with the backend that sends it)`
- `src/backends/afxdp/socket.cpp`: `AF_XDP: the buffer to transmit is not a frame of this socket's UMEM (create the packet with the backend that sends it)`
- `src/backends/rdma/backend.cpp`: `Buffer is not a send buffer`
- `src/mem/buffered_arena.cpp`: `Buffer is not part of this arena` (2 sites)
- `src/mem/buffered_arena.cpp`: `Buffer not aligned`

### `slot-state` {#code-slot-state}

**When:** a slot acquired twice or released twice (the arena, the dispatcher's program slots).

**Do:** a library invariant; report it.

- `include/mem/buffered_arena.h`: `Buffer already acquired`
- `include/mem/buffered_arena.h`: `Buffer already released`
- `src/xdp/programs/dispatcher.cpp`: `Invalid program slot index`
- `src/xdp/programs/dispatcher.cpp`: `Program slot is not in use or was already released`
- `src/xdp/programs/dispatcher.cpp`: `dispatcher: slot {} holds no kernel-side routine`
- `src/xdp/programs/dispatcher.cpp`: `dispatcher: no slot {}`

### `landing-ring-exhausted` {#code-landing-ring-exhausted}

**When:** the target already holds ATOMIC_SLOTS_PER_TARGET unreaped one-sided operations.

**Do:** reap before posting more to that target.

- `include/backends/rdma/context/landing_ring.h`: `RDMA one-sided landing ring exhausted for this target`

### `batch-state` {#code-batch-state}

**When:** a register batch used against its state: a stale or moved-from handle, a closed batch, two operations for one rank, a rank out of range. Also an await twice, more successes than operations, or 65 batches in flight.

**Do:** the Registers page's batch section.

- `src/runtime/registers/engine.cpp`: `register batches: {} already in flight`
- `src/runtime/registers/engine.cpp`: `register batch handle is stale`
- `src/runtime/registers/engine.cpp`: `register batch is closed: it completed or was abandoned`
- `src/runtime/registers/engine.cpp`: `register batch rank out of range`
- `src/runtime/registers/engine.cpp`: `register batch is issued: it takes no more operations`
- `src/runtime/registers/engine.cpp`: `register batch already has an operation for this rank`
- `src/runtime/registers/engine.cpp`: `register batch already awaited`
- `src/runtime/registers/engine.cpp`: `register batch cannot reach `, then values built at the site

### `register-use` {#code-register-use}

**When:** self() on a CLIENT node; a Register<T> handle whose T is not the register's size or whose id names no register; a second batch while one is open.

**Do:** wid() is every node's identity; create_register<T> sizes the handle; await or end the open batch, or pipeline on a second register.

- `include/runtime/registers/engine.h`: `this node is not a replica`
- `include/runtime/registers/register.h`: `register handle type size mismatch`
- `src/runtime/registers/engine.cpp`: `register `, then values built at the site
- `src/runtime/registers/engine.cpp`: `register id names no register`

### `out-of-range` {#code-out-of-range}

**When:** an index outside its range: a buffer slice, a serialised field, a landing-ring target, an atomic word outside the plane.

**Do:** a library invariant or a bad argument; the message names the range.

- `include/backends/rdma/context/base_context.h`: `RDMA: a receive slot past the pool`
- `include/backends/rdma/context/landing_ring.h`: `RDMA one-sided landing ring target out of range`
- `include/mem/buffer/base_buffer.h`: `Buffer out of range` (2 sites)
- `include/mem/buffer/fixed_buffer.h`: `Buffer out of range`
- `include/mem/buffered_arena.h`: `arena: slot index past the area` (5 sites)
- `include/utils/serializable.h`: `BinaryBuilder: the field runs past the serialized size` (2 sites)
- `include/utils/serializable.h`: `BinaryParser: the read runs past the serialized size` (3 sites)
- `src/backends/rdma/backend.cpp`: `Remote index outside the one-sided atomic scratch plane`
- `src/backends/rdma/backend.cpp`: `Atomic word outside the target's advertised plane`
- `src/backends/rdma/backend.cpp`: `Scratch index outside the one-sided atomic scratch plane`
- `src/mem/buffer.cpp`: `ViewBuffer::slice: [{}, {}) outside the {}-byte view`
- `src/mem/buffer.cpp`: `Buffer out of range`

### `bad-argument` {#code-bad-argument}

**When:** an argument the API does not allow: split(0), payload counts that match no positions, a second create_state, a second choose_backend after a register exists.

**Do:** the method's doc.

- `include/meta/update.h`: `a kernel-side routine reads one state: its updates name two State types`
- `include/runtime/actions/quorum.h`: `a quorum's threshold is at least one sender`
- `include/runtime/actions/quorum.h`: `a keyed quorum keeps at least one round`
- `src/backends/registry.cpp`: `the backend table is sealed: {} must be registered before the first Commpass::init (its id is what the cluster exchanges)`
- `src/backends/registry.cpp`: `the entry for backend {} is incomplete: {}`
- `src/backends/registry.cpp`: `the entry named {} declares the kind {} (kind#{:08x}), which is not its name's hash (kind#{:08x})`
- `src/backends/registry.cpp`: `a backend is already registered under {} (kind#{:08x}): the entry named {} would share its id`
- `src/backends/xdp_offload.cpp`: `XdpOffload::install: a Quorum routine goes through install_quorum (its handle is the quorum's)`
- `src/backends/xdp_offload.cpp`: `XdpOffload::install_quorum: not a Quorum routine`
- `src/commpass.cpp`: `no state of type {}: create_state<T>() before the kernel-side routine that reads it`
- `src/commpass.cpp`: `a state of type {} exists: one create_state<T> per type`
- `src/commpass.cpp`: `a kernel-side routine reads one state: its condition and updates name two State types`
- `src/discovery/bootstrap.cpp`: `discovery::exchange: {} payloads for {} positions (one for every peer, or one per position)`
- `src/mem/buffer.cpp`: `ViewBuffer::split: a view cannot be split into zero parts`
- `src/system/cpu/placement.cpp`: `no dedicated core: apply() has not run, or the isolation level is NONE`
- `src/xdp/programs/subprogs/quorum.cpp`: `a kernel-side quorum's threshold is at least one sender`
- `src/xdp/programs/subprogs/quorum.cpp`: `a kernel-side quorum keeps at least one round`

### `remote-interface` {#code-remote-interface}

**When:** a query or a setting that only this node's own interface supports was made on a peer's.

**Do:** ask the peer.

- `src/system/nic/network_interface.cpp`: `Cannot {} remote interface`

### `internal` {#code-internal}

**When:** a library invariant failed: a completion of the wrong type on a queue, an unknown feature kind, a registry entry registered twice, positions assigned twice.

**Do:** report it with the message.

- `src/backends/rdma/backend.cpp`: `Received work request is not a receive`
- `src/commpass.cpp`: `choose_backend after create_register: the registers' engine holds the backend chosen first`
- `src/system/cluster.cpp`: `Cluster::assign_positions: the positions are assigned once`
- `src/system/cluster.cpp`: `cluster: position {} ({}:{}) already holds a remote`
- `src/system/nic/feature.cpp`: `Unknown feature type`

## Conditions that do not throw

The conditions the loop meets and survives are counted, never thrown:
`backends::Backend::stats()` is a struct of `std::uint64_t` the loop thread
reads, and `Commpass::run()` logs it at its return.

| counter | what it counts |
|---|---|
| `stragglers` | bootstrap datagrams that reached the data port after discovery: a late hello or an exchange retransmit on the port the data plane shares with them (UDP) |
| `foreign` | bytes a receive path dropped. The causes: no frame header, a length past the bytes received, a sender outside the cluster or not the endpoint's, a UD datagram from a queue pair nobody announced |
| `foreign_completions` | RDMA send-queue completions nobody awaited: a passive READ's with no `RemoteMemory::read` waiting for it (a caller's bug) |
| `send_drains` | RDMA: drains of the send completion queue. The head of a post drains once per batch or on a low pool. A poll drains while a one-sided operation is outstanding, or once in the first idle poll after a post. The blocking verbs drain too. |
| `send_drops` | transmits the backend refused now (`send`, `broadcast`, `multicast` returned `false`); the frame is dropped and its slot freed. On UDP: a `sendto` that came back with `EAGAIN`, `ENOBUFS`, `ENOMEM`, `ENETUNREACH`, `EHOSTUNREACH`, `ENETDOWN`, `EPERM`, `ECONNREFUSED`, `EMSGSIZE` or `EINTR` twice. On AF_XDP: a transmit ring still full after one completion pass. On RDMA: a post the device refused. |
| `send_errors` | RDMA send or re-send completions with an error status (a flushed or retried-out work request to a dead peer, Appendix C.2): the slot freed, the peer marked unreachable |
| `receive_errors` | receive completions with an error status (RDMA: the slot re-posted, nothing delivered) or receive syscall errors the loop recovered from (UDP: `ECONNREFUSED`, `ENETDOWN`, `ENOMEM`, `ENOBUFS` from `recvmmsg`) |
| `unreachable_marks` | peers marked unreachable by a completion that named them dead (not by the application's `set_reachable`) |
| `tx_wakeups_refused` | AF_XDP: TX wake-ups the kernel refused for a moment (`EAGAIN`, `EBUSY`, `ENOBUFS`, `ENETDOWN`: the queue busy, a buffer short, the link in a flap). The socket retries at its next poll or before the loop blocks, at most every 100 µs, until the kernel takes it. `EAGAIN`, `ENOBUFS` and `ENETDOWN` leave the frames in the ring for the retry; `EBUSY` means the device dropped them. A streak of a second is said once at WARNING. |
| `leaked_releases` | a `net::Held` destroyed off the loop thread. The slot is not released, because the pools of the backend belong to the loop thread. The leak is counted and logged at exit. |

## How to handle

The library fails fast. Every error above is a programming error, a configuration this host
cannot honour, or an environment failure the call site cannot recover from. Two strategies
work in practice:

1. Catch at the top of `main` and log:
   ```cpp
   try {
     auto instance = Commpass::init(/* … */);
     // … register the routines …
     instance.run();
   } catch (const commpass::Error &e) {
     std::cerr << "fatal: " << commpass::to_string(e.code()) << ": " << e.what() << '\n';
     return 1;
   }
   ```
2. Let it propagate in a test or under a debugger. The message and a core dump are the
   shortest path to a fix.

Recovering inside a routine or a timer callback is rarely useful. The errors above say that
something is wrong with the host or the registration, not with the data. A peer that fails is
a state, not an error: `cluster().remote(p).reachable()` reads it. A backend that refuses a
frame returns `false` from `send` and counts it.

## Cross-references

- Lifecycle errors (init, discovery): [Lifecycle](../programming-model/lifecycle.md).
- Backend errors and the counters (`send`, `poll`): [Backend implementations](backends.md).
- Isolation errors: [CPU & isolation](isolation.md).
- Register errors (`create_register`, the one-sided plane, the batches): [Registers](../programming-model/registers.md).
- Errors of the kernel-side routines and the DSL: [Kernel-side routines](../programming-model/kernel-actions.md), [DSL](../programming-model/dsl.md).
