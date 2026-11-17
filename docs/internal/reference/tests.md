# Tests

!!! info "Source of truth"
    `tests/CMakeLists.txt` and `examples/protocols/CMakeLists.txt` define the three binaries, their labels and the
    three script tests. The suites live under `tests/unit/`, `tests/privileged/`, `examples/protocols/tests/` and
    `examples/clean/tests/`. `tests/support/` holds the headers they share. The script tests call
    `tools/two_proc_smoke.sh` and `tools/install_consumer.sh`. `analysis/docs/test_tests_page.py` pins that every
    test file is on this page and that every file named here exists. `cloudlab/tests/test_layout.py` pins the
    layout.

The tests are three Google Test binaries, split by what a test needs.
Each is registered through `gtest_discover_tests` with a label.
Two scripts add three more tests: `tools/two_proc_smoke.sh` runs twice and `tools/install_consumer.sh` once.

Many test names contain `RefusedByCode`, and some `RefusedByName`.
Both mean that the call throws a `commpass::Error` and the test compares its `code()`.
A few of these tests check only the class of the exception.

| Directory | Binary | Label | Runs where |
|---|---|---|---|
| `tests/unit/` | `commpass_test` | `unit` | Any machine, as the user. It covers the types, the parsers, the code generation, the timers, the XDP compiler and every test over the loopback, UDP included. |
| `tests/privileged/` | `commpass_privileged_test` | `privileged` | As root, on a node with the test interface. These tests attach XDP or need the NIC named by `COMMPASS_TEST_IFACE`, an RDMA device, a veth pair, a netfilter rule or a cgroup. They skip without root. |
| `examples/protocols/tests/`, `examples/clean/tests/` | `commpass_protocols_test` | `protocols` | Any machine. It covers the protocol cores, the shared headers of the examples and the short programs under `examples/clean/`. |
| `tools/two_proc_smoke.sh` | The script tests `two_proc_smoke` and `two_proc_smoke_io_uring` | `privileged` | Two `abd_ycsb` processes on one host over the loopback, over UDP. The second test runs the same over the io_uring example backend and exists when the tree was built with liburing. Both skip without root with exit code 77. |
| `tools/install_consumer.sh` | The script test `install_consumer` | `unit` | Installs the build into a scratch prefix, configures `tests/install/` against it and runs the consumer. With liburing on the host it also runs `plugin`, the io_uring example backend compiled against the installed package. A sanitizer build does not register this test. |
| `tests/support/` | Headers only | none | Shared by the three binaries and listed in the next table. |

The headers under `tests/support/`:

| Header | What it gives a test |
|---|---|
| `probe_backend.h` | A backend that never touches a wire and records what was sent through it. |
| `peers.h` | Peers built field by field through the discovery record, without a NIC. |
| `frames.h` | A frame of a given payload type built over a scratch buffer. |
| `privilege.h` | The guard for a loopback test that binds a socket to the device. |
| `two_process.h` | A forked child for the tests that need two instances, with its exit code and message returned. |
| `conformance.h` | The rig of the backend contract: a numbered burst from a child process and the assertions every backend meets. |
| `rdma_rig.h` | A two-process RDMA rig on the test interface. |
| `counting_new.h` | The allocation count of the process, read by the tests that pin a path as allocation-free. |
| `fake_sysfs.h` | The sysfs tree of a made-up host under a temporary directory. |
| `path_without_clang.h` | `PATH` without clang for the rest of a scope. |
| `have_clang.h` | Whether clang is on `PATH`, for the tests that compile a BPF program. |
| `shell.h` | A shell command run from a privileged test: `ip` and `nft`. |
| `veth_handshake.h` | The veth pair of a test, and the handshake that puts its far end into a forked child's network namespace. |
| `xdp_hold.h` | A foreign XDP program held on an interface for a while. |
| `libbpf_print.h` | A variadic shim over the print callback of libbpf. |
| `afxdp_access.h`, `rdma_access.h`, `udp_access.h`, `xdp_access.h` | Test-only access to the AF_XDP, RDMA and UDP backends and to the XDP dispatcher. |
| `engine_access.h`, `loop_access.h`, `state_access.h` | Test-only access to the register engine, to the loop of an instance and to its states. |

## Where a test goes

The directory decides the binary and the privilege.
The area under it is the layer of the file under test, named as the directories of `include/`:
`utils`, `mem`, `net`, `system`, `discovery`, `meta`, `xdp`, `backends` and `runtime`.
The tests of `Commpass` itself go under `facade`.
A test is `tests/unit/<area>/<name>_test.cpp` or `tests/privileged/<area>/<name>_test.cpp`.
A protocol test is `examples/protocols/tests/<name>_test.cpp`, and a test of the short programs is `examples/clean/tests/<name>_test.cpp`.
CMake globs these directories without `CONFIGURE_DEPENDS`, so re-run the configure step for a new file.
When you add or change a public-API behaviour, add a test.

The NIC-bound privileged tests read `COMMPASS_TEST_IFACE`, the interface they probe.
They skip when it is unset or when the process is not root.
A test over the loopback belongs in `tests/unit/`.
It uses the guard of `tests/support/privilege.h` if it binds a socket to the device.

Three rules hold for a new test:

- A privileged test asserts a relation between what it probes and what the library returns, never a constant of one testbed.
- A timing test asserts bounds relative to the interval it tests, never absolute wall-clock numbers.
- A test that touches process-wide state, such as the cache directory of the XDP compiler or a cgroup, names it per process and per test and puts it back afterwards.

## Running them

```sh
ctest --preset debug                  # every binary; the privileged tests skip without root
ctest --preset debug -L unit          # one label: unit | privileged | protocols
ctest --preset debug --verbose        # print individual cases
./build/debug/tests/commpass_test     # invoke a binary directly (gtest flags work)
just vm-test                          # every binary as root on VM node1, the test interface set
just vm-test "Discover.*"             # a subset
```

`just vm-test` runs the play `ansible/commpass/unit_tests.yaml` on the first node.
The play finds the interface that bears the cluster address and passes it as `COMMPASS_TEST_IFACE`.
The scenario matrix runs the same play as its `unit tests (ctest as root)` cell on the first node of each CloudLab tier.
Its `unit tests (asan)` and `unit tests (tsan)` cells build and run the tests under the sanitizers on the VM only.

## `commpass_test` (`tests/unit/`)

### `utils`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/utils/error_test.cpp` | `Error` | The error classes and codes. Every error carries a code, and every code has a stable, unique name. The backend codes are named by their word, and the landing ring's code belongs to `LogicError`. |
| `tests/unit/utils/fnv_test.cpp` | `Fnv` | FNV-1a against the published values of its authors, at 32 and 64 bits. One step is one byte XORed, then multiplied. |
| `tests/unit/utils/intervals_test.cpp` | `Utils`, `Intervals` | Interval strings such as `0-3,5` parsed, printed and inverted. The `size_t` inversion starts from zero. A word that is no number, or a number past `int`, is refused. |
| `tests/unit/utils/logger_test.cpp` | `Logger` | A line prints its prefix and message at or above the level. The level is atomic and the last writer wins. The output of libbpf reaches the logger at DEBUG. Initialisation leaves the buffering of stdout alone. WARNING is the default level in every build. |
| `tests/unit/utils/policy_test.cpp` | `Policy` | `Policy::AUTO` resolves by the interval. |
| `tests/unit/utils/serialization_test.cpp` | `Serialization`, `RdmaPort` | The byte order of a hand-built serializable type. The helpers are concepts, not bases. An RDMA port holds one default GID. |

### `mem`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/mem/buffer_test.cpp` | `ViewBuffer` | A slice beyond the end is refused and a slice at the end is empty. A split into zero parts is refused. |
| `tests/unit/mem/buffered_arena_test.cpp` | `BufferedArena` | The arena's pools and slots. The default pools and the default geometry are the constants. A foreign buffer throws `LogicError` (`foreign-buffer`), and a zero pool is an empty area. The most recently released slot comes first, and a specific slot can be acquired. A double acquire or release throws `LogicError` (`slot-state`). The area's bytes are contiguous and every slot starts on a cache line. The third area is the landing area. A geometry of 4096-byte slots lays them on its stride. |
| `tests/unit/mem/arena_geometry_test.cpp` | `ArenaGeometry` | The defaults of the geometry are the arena's constants. The stride is the cache-line multiple above the slot. A mismatch is named field by field. |
| `tests/unit/mem/state_test.cpp` | `State` | A created state is plain memory with a page-rounded mapping. States of two types coexist, and a second state of one type throws `LogicError` (`bad-argument`). The handle outlives the instance. |

### `net`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/net/frame_filter_test.cpp` | `BootstrapStraggler`, `FrameFilter` | A bootstrap datagram is recognised by its magic, and a short payload or one without the magic is not. The filter classifies by the first byte. A length beyond the bytes or a sender outside the cluster is dropped. |
| `tests/unit/net/frame_header_test.cpp` | `FrameHeader` | The frame header's layout is pinned. A wrong magic or version is invalid. |
| `tests/unit/net/frame_test.cpp` | `Frame`, `Held` | A received frame names its sender by position and carries the body. A typed read past the bytes is refused. A frame without an owner is not takable. A second take throws `LogicError` (`taken-twice`), and a forbidden one `LogicError` (`frame-not-takable`). The slot is released when the `Held` dies. A moved-from `Held` releases nothing. |
| `tests/unit/net/wire_test.cpp` | `Wire` | The big-endian helpers of the wire. A value is written and read most significant byte first. A 64-bit value round-trips at an offset. The helpers are constant expressions. |
| `tests/unit/net/ip_address_test.cpp` | `IpAddress` | An address is a plain four-byte value, hashed and compared by its bytes. `to_string` is thread-safe. `is_multicast` is the class D range. |
| `tests/unit/net/ip_header_test.cpp` | `IpHeaderTest` | The IPv4 checksum matches a known vector and is recomputed, not accumulated. The header wrappers are trivially copyable. |
| `tests/unit/net/position_test.cpp` | `Position` | Positions order by address then port, in host order, independent of the list's order. A list without self is refused. A position formats as a number and hashes. |
| `tests/unit/net/rdma_port_gid_test.cpp` | `RdmaPort` | A record may carry an RDMA port without a GID. Reading the default GID of such a port throws `EnvironmentError` (`no-rdma-port`). |
| `tests/unit/net/socket_buffer_test.cpp` | `Socket`, `SocketBuffer` | The UDP socket's receive and send buffers grow on request, and a small request is granted in full. Binding to an unknown interface index is refused. The socket binds to the loopback by index. |

### `system`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/system/cluster_position_test.cpp` | `ClusterPosition` | Positions come from the list, not from the discovery order. Asking for the remote at this node's own position or at an unknown one throws `LogicError` (`unknown-position`). Two processes on one host have distinct positions. The quorum tally is keyed by position. A second remote at an occupied position is refused. |
| `tests/unit/system/kernel_version_test.cpp` | `KernelVersion` | A release string is parsed and ordered by major, minor and patch. The running kernel parses. A field that is no number is refused. |
| `tests/unit/system/multiproc_identity_test.cpp` | `MultiProcIdentity`, `BootstrapDeadline`, `BootstrapRetransmit` | Identity is the pair of IP and port: at the peer-list parse, in the self-filter and in the cluster's resolution. AF_XDP co-location is decided from the records. The bootstrap survives a dropped hello or a dropped first exchange, and retransmits while the socket is busy. With a deadline it gives up and names the silent peer. |
| `tests/unit/system/network_interface_move_test.cpp` | `NetworkInterfaceMove`, `NetworkInterfaceFabric`, `NetworkInterfaceName`, `NetworkInterfaceRemote` | Construction and assignment carry every field. The link layer is not the multicast flag. An unknown interface name throws `EnvironmentError` (`no-interface`) with a plain sentence that names it. A refused ioctl and an unknown index throw with the interface, the action and the system's error. A call that needs the host throws `LogicError` (`remote-interface`) on a remote interface, with the words of its action. |
| `tests/unit/system/power_test.cpp` | `Power` | The power state on made-up trees. The governor is written and restored. A host without cpufreq skips the governor silently. Without root the hold is skipped with one warning. |
| `tests/unit/system/queue_interrupt_test.cpp` | `QueueInterrupt` | The interrupt of a queue on made-up `/sys` and `/proc` trees. It is found by the naming of the mlx5, mlx4 and virtio-net drivers, and an unknown driver or queue has none. An affinity is written and restored. A queue vector that refuses the write is skipped by the device-wide move. |
| `tests/unit/system/topology_test.cpp` | `Topology`, `Placement` | The host as sysfs tells it, on the made-up tree of `tests/support/fake_sysfs.h`. The automatic choice skips core 0 and the SMT siblings and prefers the node of the NIC. Boot-isolated cores come first under PREFER, and REQUIRE without any throws `EnvironmentError` (`isolation`). An offline core is neither chosen nor accepted. An impossible core set throws `ConfigError` (`isolation`) before any cgroup is touched. HIGH_PERFORMANCE needs four cores. |
| `tests/unit/system/configuration_test.cpp` | `Configuration` | `Options::system` is the configuration in force until `config_options`. `config_options` after `run` throws `LogicError` (`config-after-run`). Several queues are checked against the NIC, and another queue list after `init` throws `ConfigError` (`queues`). A failed prologue leaves the instance reconfigurable. |
| `tests/unit/system/placement_test.cpp` | `Placement` | `IsolationLevel::NONE` holds nothing. An impossible core set is reported. |
| `tests/unit/system/rdma_port_rule_test.cpp` | `RdmaPortRule` | The rule from a netdev to its port on VPI devices. The Ethernet netdev gets its RoCE port, and the IPoIB netdev gets the InfiniBand port by the fallback. An active port that names the netdev wins over an inactive one. A software device has no hardware multicast group. |

### `discovery`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/discovery/bootstrap_round_test.cpp` | `BootstrapRound` | The bootstrap round. Two peers complete once each. A wrong-sized or oversized reply is dropped and the deadline names the peer. A late hello is answered with the record. A rejected payload keeps the peer pending. A heard peer that has not confirmed is asked again before the round leaves. A confirmed round leaves at once. |
| `tests/unit/discovery/peer_list_mismatch_test.cpp` | `PeerListMismatch` | A record from a peer with another peer list throws `ConfigError` (`peer-list-mismatch`). |
| `tests/unit/discovery/peers_builder_test.cpp` | `PeersBuilder` | The peer builder of the test support round-trips the fields a test needs. Its defaults are a member on the default port. |
| `tests/unit/discovery/record_test.cpp` | `DiscoveryRecord` | The record's layout is pinned, with two blobs byte for byte. Blobs round-trip and are bounded. A blob of an unregistered kind is skipped. Another version or a malformed blob is refused. The remote system is built from the record. The RDMA blob carries the port, the atomics, the link layer and the geometry. The AF_XDP blob carries the queue set. |
| `tests/unit/discovery/malformed_blob_test.cpp` | `MalformedBlob` | A capability blob that a hook refuses leaves its peer pending until the deadline. The test skips where the process may not bind a socket to the device. |
| `tests/unit/discovery/serialization_probe_test.cpp` | `SerializationProbe` | The local system round-trips through the record. |

### `meta`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/meta/expression_test.cpp` | `Expression`, `MetaExpression`, `Updates` | The expansion of the DSL at registration. A packet field and a state field expand to a base with an offset. Updates join in registration order. Updates naming two states throw `LogicError` (`bad-argument`). A field of another type or past the state throws `ConfigError` (`dsl-field`). `names_packet` reads the fields the updates recorded, not the text. |
| `tests/unit/meta/payload_tag_test.cpp` | `PayloadTag` | The tag is the hash of the type's name. Two types of one size have different tags. A specialisation overrides the hash. The 16-bit tag is the folded 32-bit FNV-1a. |
| `tests/unit/meta/lambda_test.cpp` | `Lambda` | The two forms of an update are told apart at compile time. |

### `xdp`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/xdp/socket_redirect_elf_test.cpp` | `SocketRedirectElf`, `FrameWire` | The AF_XDP redirect's embedded object names its entry, its queue map and its port word. The port is set before the load. The frame header and the programs share one definition. |
| `tests/unit/xdp/xdp_compiler_test.cpp` | `XdpCompilerTest` | The compiler produces an object. A rejected program carries the diagnostic and is kept and named. A second compile is served from the cache, and a failure is not cached. Concurrent compiles of one source both succeed. The store key is the source and the compiler's flags, not its version. A hit in the store needs no clang, and a miss without clang throws `ConfigError` (`compiler-missing`). An object that is not an ELF is recompiled. |
| `tests/unit/xdp/dispatcher_elf_test.cpp` | `DispatcherElf` | The dispatcher's embedded object opens, names its entry and carries the used word. It carries the sixteen slot functions. |
| `tests/unit/xdp/xdp_probe_cache_test.cpp` | `XdpProbe`, `XdpProbeCache` | A probe result is cached per interface and a failure is not. `fresh` bypasses the cache. Whether this process may attach follows its capabilities. The probe program opens and names its entry. |
| `tests/unit/xdp/xdp_program_entry_test.cpp` | `XdpProgramEntry`, `XdpMap`, `XdpProgram` | The program entry is looked up by name, and a missing one throws with the name in the message. The pin path of a map is a parameter with a default. The return-now bit is unsigned in the generated programs. |
| `tests/unit/xdp/xdp_quorum_codegen_test.cpp` | `XdpQuorumCodegen`, `XdpTimeoutCodegen`, `Snippets`, `ReceiveProgram`, `CodeBuilder`, `XdpCodegen` | The generated quorum program. Its map value holds one bit per position, and a position outside the cluster sets no bit. The sender is counted from the frame header. A keyed program keeps one entry per key, where a greater key claims the entry and a smaller one is dropped. The updates run once when the tally reaches the threshold. Zero rounds or a zero threshold throws `LogicError` (`bad-argument`). The timeout program's echo swaps the addresses, and its arm program exists only where syscall programs exist. Every inlined helper carries the attribute. The receive program gates on the sender. A routine without a state gets a one-byte map. A condition of another type is refused before generation. |
| `tests/unit/xdp/subprogram_golden_test.cpp` | `SubProgramGolden` | The C of the three kernel-side generators for one fixed specification, with and without the echo. The output is compared against the fixtures under `golden/`. Setting `COMMPASS_GOLDEN_UPDATE` in the environment rewrites them. |

### `backends`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/backends/afxdp_kernel_rule_test.cpp` | `AfxdpKernelRule` | The mlx5 kernel rule. A kernel below 6.17 warns and names the rule. Other drivers and newer kernels are quiet. |
| `tests/unit/backends/multicast_by_port_test.cpp` | `MulticastByPort` | The cluster-wide multicast decision by the peers' ports. Mixed ports take the unicast loop. A group is used when it is set and the ports agree. Without a group it is the limited broadcast. |
| `tests/unit/backends/udp_multicast_group_test.cpp` | `UdpMulticast` | A group is joined and left on the loopback, read from `/proc/net/igmp`. A non-multicast group throws `ConfigError` (`udp-multicast-group`). Two instances on two ports take the unicast loop. A stranger's datagram to the group is dropped. The loop allocates nothing per multicast. |
| `tests/unit/backends/afxdp_queue_set_test.cpp` | `QueueSet` | The AF_XDP queue set resolved from the request. An empty request is queue 0 on a NIC that steers and every queue on one that does not. One queue with steering is that queue, and two are refused. A proper subset without steering is refused. A queue the NIC lacks is refused. More queues than the mask holds are refused without steering. |
| `tests/unit/backends/atomic_order_test.cpp` | `AtomicOrder` | The byte-order probe of the one-sided atomics reads the responder's answer. The shims follow the decision. |
| `tests/unit/backends/backend_capabilities_test.cpp` | `BackendCapabilities`, `SlotOwner`, `Held` | A backend without a plane returns null from every accessor. A multicast object is used before the broadcast fallback. The facade names the missing plane. A release on the delivering thread reaches the backend. A `Held` destroyed off the loop thread is counted, not released. A `Held` that outlives its backend releases nothing. A frame taken and dropped in its callback holds nothing. |
| `tests/unit/backends/backend_conformance_udp_test.cpp` | `BackendConformance`, `UdpGeometry`, `UdpFrames` | The backend contract over UDP on the loopback. A slot above the MTU throws `ConfigError` (`slot-exceeds-mtu`). With every receive slot held, the next step throws `ConfigError` (`capacity`). |
| `tests/unit/backends/backend_conformance_io_uring_test.cpp` | `BackendConformance`, `IoUring` | The io_uring example backend registers under its name. A probe that cannot set up a ring says unsupported. A broadcast refused for every peer returns `false` and gives its slot back once. The backend contract runs over the loopback. A tree built without liburing has only the conformance test, which skips and says why. |
| `tests/unit/backends/backend_position_test.cpp` | `BackendPosition` | A send to self or past the cluster is refused before a slot is taken. |
| `tests/unit/backends/landing_ring_test.cpp` | `LandingRing`, `WorkRequestId` | The bookkeeping of the one-sided landing slots, without a device. Acquiring to exhaustion throws, and a completion relieves it. A freed slot gets a new generation. Stale and duplicate completions are tolerated. The work request id packs its fields independently. |
| `tests/unit/backends/ibutils_test.cpp` | `IbUtils` | An unknown device is refused without leaking the device list. |
| `tests/unit/backends/multicast_decision_test.cpp` | `MulticastDecision` | The multicast group is a cluster-wide decision. One node without an Ethernet port turns the group off for everyone. |
| `tests/unit/backends/multicast_group_test.cpp` | `MulticastGroup` | Each cluster has its own group, the same on every node. The group of a known cluster is unchanged. The group is an IPv6 address the switch can learn. |
| `tests/unit/backends/one_sided_default_test.cpp` | `OneSided` | A backend without the plane returns null. A completion names the kind of its operation. |
| `tests/unit/backends/payload_limit_test.cpp` | `PayloadLimit` | Exactly the limit is accepted and one byte more is refused. The AF_XDP limit follows the MTU and the frame. |
| `tests/unit/backends/rc_queue_pair_test.cpp` | `RcQueuePair` | The one-sided depths of the RC pairs are bounded by the device limits. The per-peer retry policy is patient but finite on a software device and fail-fast on hardware. |
| `tests/unit/backends/rdma_mtu_test.cpp` | `RdmaMtu` | The MTU enum maps to bytes. The UD payload limit is the active MTU less the GRH. A value outside the enum falls back. |
| `tests/unit/backends/rdma_receive_queue_test.cpp` | `RdmaReceiveQueue` | A group slot goes back to the group and the rest to the shared queue. The layout follows the geometry. The group's queues hold as many frames as the unicast ones. |
| `tests/unit/backends/rdma_verbs_objects_test.cpp` | `RdmaVerbsObjects` | The verbs objects own their handle like a value. An empty queue or pair owns nothing. A pair moved from an empty one stays empty. |
| `tests/unit/backends/registry_test.cpp` | `Registry` | The backend registry and the names of its backends. The kind is the hash of the name. An add after the seal is refused. A program registers a kind the core does not know. An unregistered kind throws `ConfigError` (`unknown-backend`). An entry with a null hook or a missing part throws `LogicError` (`bad-argument`), and the message names the part. The builtin table is in priority order. Support follows the record, and the first backend every node supports is chosen. Two co-located AF_XDP records without steering fall to UDP. |
| `tests/unit/backends/send_fanout_test.cpp` | `SendFanoutTest` | A broadcast releases its slot on the last completion. Zero remotes release at once. Slots are independent. |
| `tests/unit/backends/umem_frame_test.cpp` | `UmemFrame` | The frame base masks the headroom. |

### `runtime`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/runtime/actions_lifetime_test.cpp` | `ActionsLifetime` | A routine built from temporary callables copies them. A short frame never matches, never runs an update and never enters a quorum tally. The quorum fires once on the k-th distinct sender, and a repeat vote runs nothing. A keyed quorum keeps one tally per key. A greater key claims the entry and the eviction is counted. A late vote for a smaller key is dropped. A zero threshold or zero rounds throws `LogicError` (`bad-argument`). |
| `tests/unit/runtime/backend_timeout_test.cpp` | `BackendTimeout` | A two-process cluster on the loopback. An idle step returns false at its deadline. |
| `tests/unit/runtime/deadline_test.cpp` | `DeadlineBudget` | `registers::Deadline` alone, with no cluster and no register. The default is unbounded. A bounded budget forwards its positive remainder, also when expired. |
| `tests/unit/runtime/loop_test.cpp` | `Loop` | The loop. A step inside a routine, a timer body or a callback throws `LogicError` (`reentrant-step`). A handle used from another thread posts its operation. A BALANCED timer blocks three quarters of the wait, then spins to its deadline. Timers fire in deadline order, and a late cron rebases. `stop()` from another thread wakes a blocked run. A step keeps polling to its deadline while the backend's arming asks for another poll. The power level floors the wait mode. A readiness wake without an event is waited through to the deadline. |
| `tests/unit/runtime/register_options_test.cpp` | `RegisterOptions` | The check of the retransmission options at creation. A floor above the ceiling throws `ConfigError` (`register-config`), and the message names both values. A floor or a ceiling of zero or less is refused. A give-up bound that overflows is refused. A floor equal to the ceiling, a `give_up_after` of zero and the defaults are accepted. |
| `tests/unit/runtime/register_plane_test.cpp` | `RegisterPlane` | The resolution of the plane. `AUTO` takes the message plane without a one-sided plane. An explicit `ONE_SIDED` still throws its gate. The gate names the first failure. |
| `tests/unit/runtime/register_batch_test.cpp` | `RegisterBatch` | The batch. One operation per rank, and peer tables keyed by position. Two batches in flight complete independently. `await` drives the loop and is refused inside a routine. `on_complete` runs at the k-th success. An unknown register id throws `LogicError` (`register-use`). The retransmit interval follows the measured round trip, and a retransmitted rank gives no sample. A replica that never answers is given up after the bound, and a slow one is not. A given-up replica returns on a probe. A second batch on one register throws `LogicError` (`register-use`). A settled engine allocates nothing per batch. A reply naming an ended batch's op id is counted stale. |
| `tests/unit/runtime/counting_new_test.cpp` | `CountingNew` | The counting global `operator new` counts an allocation. The test skips under a sanitizer. |
| `tests/unit/runtime/register_core_test.cpp` | `ReplyCache` | The reply cache. The first op is executed. The same op id is replayed, a newer one executes and an older one is dropped. A replay requires the cached register too. |
| `tests/unit/runtime/register_deadline_test.cpp` | `RegisterDeadline` | A served write and read complete within the bound. A silent replica times out within it. A killed replica fails the batch that needs it on the message plane. |
| `tests/unit/runtime/register_id_test.cpp` | `RegisterId` | The id is the hash of the name. A colliding name exists and is distinct. The header carries the plane and an error kind. |
| `tests/unit/runtime/register_message_test.cpp` | `RegisterMessage` | The header layout, the kinds and the version of the wire message are pinned. |
| `tests/unit/runtime/register_mismatch_test.cpp` | `RegisterMismatch`, `RegisterCollision` | A replica holding another size fails the batch with `ConfigError` (`register-mismatch`). Two names with one hash are refused at create. |
| `tests/unit/runtime/register_primitive_test.cpp` | `RegisterPrimitive` | Read, write and CAS are served and replied. A retransmission is replayed from the cache without re-executing. The cache has one entry per client and register. Reads bypass it. |
| `tests/unit/runtime/register_role_test.cpp` | `RegisterRole`, `CommpassRoutines` | The membership roles. A mixed cluster splits the rank spaces. A member serves a sender in the client role. The fan-out of a batch targets replicas only. A reply from a client sender is dropped. On a local client `self()` throws and `wid()` works. An empty replica set throws at create. The routine table is read from outside the facade. |
| `tests/unit/runtime/register_tag_test.cpp` | `RegisterTag` | The packing of the tag round-trips. The integer order is lexicographic. Zero is the smallest. |
| `tests/unit/runtime/routine_table_test.cpp` | `RoutineTable` | A frame reaches the routines of its tag only. A frame without a routine is dropped and counted. A short frame is gated once per bucket. Two types with one tag are refused, and a claimed tag collides like a registered one. A three-parameter update receives the frame. A frame of a tag with an ack is not takable. |

### `facade`

| File | Suites | What it covers |
|---|---|---|
| `tests/unit/facade/commpass_run_test.cpp` | `CommpassRun` | The backend's counters are logged when `run()` leaves with an exception too. |
| `tests/unit/facade/facade_traits_test.cpp` | `FacadeTraits` | Compile-time assertions that the facade moves without throwing and does not copy. Its one test includes the facade header alone and expects the dispatcher to stay declared and not defined. `analysis/layering/check_includes.py` checks the include lines themselves. |
| `tests/unit/facade/keyed_quorum_test.cpp` | `KeyedQuorum` | The facade's keyed `quorum` over three UDP processes on the loopback. Two voters send two rounds, and the quorum fires once per round. |
| `tests/unit/facade/run_stop_test.cpp` | `RunStop` | `stop()` from a cron, from a receive callback, from another thread, before `run()` and on a moved-from instance. `cron` and `timeout` bind their arguments. |
| `tests/unit/facade/single_node_test.cpp` | `SingleNode` | A single-node instance applies `Options::log_level`. It moves and its references survive. |
| `tests/unit/facade/two_process_test.cpp` | `TwoProcess` | The fork helper of the two-instance tests. The child's exit code and message come back. An invalid child is refused, not waited on. A child still running when its handle goes is killed and reaped. A child already waited for is not touched again. |
| `tests/unit/facade/unprivileged_init_test.cpp` | `Unprivileged` | `init` without root. A single node over UDP needs no root. Two UDP instances in one process exchange a frame. An empty interface name throws `ConfigError` (`invalid-option`), and an unknown one `EnvironmentError` (`no-interface`). Another interface is described on request and once. The BALANCED grace reaches the loop from the options. |

## `commpass_privileged_test` (`tests/privileged/`)

### `system`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/system/cgroup_test.cpp` | `CGroupTest` | The assigned cores take effect. A refused write is an `EnvironmentError`. An empty initial state is restored as the effective set. |
| `tests/privileged/system/local_system_test.cpp` | `LocalSystem` | The local system describes the one interface it is given, and others on request. The test interface's driver is known and the loopback has none. |
| `tests/privileged/system/nic_queues_test.cpp` | `NicQueues` | The RX queue count is at least one. The test interface's MTU is plausible. |
| `tests/privileged/system/power_test.cpp` | `Power` | The power hold keeps the latency request and the governor. An instance under HIGH_THROUGHPUT holds the power state for its life. |
| `tests/privileged/system/isolation_levels_test.cpp` | `IsolationLevels` | HIGH_PERFORMANCE moves every sibling cgroup. BALANCED moves `user.slice` only. |
| `tests/privileged/system/queue_interrupt_privileged_test.cpp` | `QueueInterrupt`, `Configuration` | The configured queue's interrupt on the test NIC follows the rule. A second run moves nothing twice. A queue the NIC lacks throws `ConfigError` (`queues`). |
| `tests/privileged/system/placement_cores_test.cpp` | `Placement` | An explicit core set is applied and restored. |
| `tests/privileged/system/placement_hold_test.cpp` | `Placement` | One isolation holder per process. A second holder throws `ConfigError` (`isolation-in-use`), and the destructor releases the hold. A second instance asking for isolation throws the same error at its `run()`. Applying the placement pins the calling thread to the dedicated core. |

### `discovery`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/discovery/discover_test.cpp` | `Discover` | The support flags follow the probes of the test interface. |

### `xdp`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/xdp/ack_kernel_udp_test.cpp` | `AckKernelUdp` | The kernel-side echo reaches a UDP receiver on another port. A stranger's frame with the right tag is not echoed. |
| `tests/privileged/xdp/quorum_kernel_two_senders_test.cpp` | `QuorumKernelTwoSenders` | Two processes on one host are two voters. Keyed rounds fire once each, and a greater key claims the entry. |
| `tests/privileged/xdp/state_offload_test.cpp` | `State` | A kernel-side routine offloads the state it reads and keeps the handle valid. A second routine on the same state reuses the map. A routine naming a state never created throws `LogicError` (`bad-argument`). |
| `tests/privileged/xdp/tag_collision_kernel_test.cpp` | `TagCollisionKernel` | A kernel-side routine cannot take the tag of another type. |
| `tests/privileged/xdp/timeout_kernel_test.cpp` | `TimeoutKernel` | The kernel timer fires without a first packet, skipped on a kernel without syscall programs. The echo of a timeout routine reaches the sender. |
| `tests/privileged/xdp/timeout_kernel_shape_test.cpp` | `TimeoutKernelShape` | An expiry update naming a packet field is refused. |
| `tests/privileged/xdp/kernel_routine_removal_test.cpp` | `KernelRoutineRemoval` | The slot of a removed routine is taken by the next registration. A removed quorum's handle is refused as stale. A removed routine no longer runs. |
| `tests/privileged/xdp/compiler_missing_test.cpp` | `CompilerMissing` | On a node without clang, the first kernel-side routine is refused by an error that names its user-space twin. |
| `tests/privileged/xdp/dispatcher_busy_test.cpp` | `DispatcherAttach` | The dispatcher's attach waits out a probe that holds the interface for a moment. A program that stays makes the attach throw `EnvironmentError` (`xdp-attach`). |
| `tests/privileged/xdp/dispatcher_chain_test.cpp` | `DispatcherChain` | Only the dispatcher's used slots run, and a cleared bit stops its slot. The bit follows the link. |
| `tests/privileged/xdp/xdp_link_test.cpp` | `XdpLink` | A crashed process leaves no program behind. |
| `tests/privileged/xdp/xdp_probe_busy_test.cpp` | `XdpProbe` | A busy interface throws `EnvironmentError` (`xdp-attach`) and is not read as no support. Concurrent probes of one interface both succeed. A probe that meets its own process's dispatcher returns its mode at once. |

### `backends`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/backends/backend_conformance_test.cpp` | `BackendConformance` | The backend contract over RDMA on the test interface. AF_XDP over a veth pair keeps every frame of a burst and resumes after an empty fill ring. A held AF_XDP frame leaves the fill ring and returns to the pool. |
| `tests/privileged/backends/afxdp_wakeup_test.cpp` | `AfxdpWakeup` | The fill ring's wake-up. An empty poll refills and wakes the kernel when the ring asks, and sends no wake-up when it does not. A held ring is handed over a batch per kick and drained by the loop. Two empty polls within the limiter send one wake-up. |
| `tests/privileged/backends/data_path_test.cpp` | `DataPath` | A round trip carries the bytes over UDP, over RDMA and over AF_XDP on a veth pair. UDP delivers exactly the length. AF_XDP also round-trips on a port other than the default, and its multicast reaches a peer on another port. The UDP multicast group reaches the other namespace. |
| `tests/privileged/backends/afxdp_steering_privileged_test.cpp` | `AfxdpSteering` | The steering rule is gone after the backend. The socket binds to the configured queue and the rule steers to it. |
| `tests/privileged/backends/afxdp_multi_queue_test.cpp` | `AfxdpMultiQueue` | A veth pair with four queues and no steering. Every queue gets a socket and frames. A frame re-sent from the socket of another queue leaves its fill ring. |
| `tests/privileged/backends/rdma_large_slot_test.cpp` | `RdmaLargeSlot`, `RdmaGeometry` | A 4000-byte payload crosses the unicast path of RDMA. A peer with another geometry throws `ConfigError` (`peer-record`). |
| `tests/privileged/backends/killed_peer_test.cpp` | `KilledPeer` | A flushed one-sided completion marks the peer unreachable. A batch that needs an unreachable replica fails at once with `EnvironmentError` (`peer-unreachable`). |
| `tests/privileged/backends/multicast_retx_test.cpp` | `MulticastRetx` | An echoed group frame gives its slot back to the group. |
| `tests/privileged/backends/passive_region_test.cpp` | `PassiveRegion` | The key the handshake advertises covers the passive area alone. |
| `tests/privileged/backends/rdma_no_peers_test.cpp` | `RdmaNoPeers` | The RDMA backend builds no multicast group on a cluster without peers. |
| `tests/privileged/backends/rdma_send_drain_test.cpp` | `RdmaSendDrain` | One-sided completions reach the handler from `poll`, and a reported completion counts as an event. An idle poll drains the send queue once after a post, and a poll that delivers a frame skips the drain. A blocking verb inside a completion handler throws `LogicError` (`nested-wait`). An errored receive completion is counted and reposted. A failed send completion and a refused post free their slot. The group holds an MLD membership. A frame re-sent from inside its slot goes out under its slot. |
| `tests/privileged/backends/rdma_verbs_objects_test.cpp` | `RdmaVerbsObjects` | A moved-from queue pair owns nothing and the moved-to pair is usable. |
| `tests/privileged/backends/ud_context_test.cpp` | `UdContext` | One datagram over the UD context on rxe. |
| `tests/privileged/backends/udp_send_refused_test.cpp` | `UdpSendRefused` | A refused transmit returns false and is counted. A send after a refusal still works and no slot leaks. A foreign packet throws `LogicError` (`foreign-buffer`). |

### `runtime`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/runtime/timeout_handle_test.cpp` | `TimeoutHandle` | The handle of a timeout survives later registrations. |
| `tests/privileged/runtime/register_auto_test.cpp` | `RegisterPlane` | `AUTO` takes the one-sided plane when every gate holds. |

### `facade`

| File | Suites | What it covers |
|---|---|---|
| `tests/privileged/facade/two_instances_test.cpp` | `TwoInstances` | Two instances share one dispatcher on one interface. A second instance attaches again after the first is gone. Kernel-side routines are registered from two threads at once. |

## `commpass_protocols_test` (`examples/protocols/tests/`, `examples/clean/tests/`)

| File | Suites | What it covers |
|---|---|---|
| `examples/protocols/tests/bench_test.cpp` | `BenchSortServed` | The samples of a benchmark are sorted while the caller steps its loop. The percentiles read the sorted samples. A throwing step propagates after the sorter joined. |
| `examples/protocols/tests/active_disk_paxos_test.cpp` | `ActiveDiskPaxosRules`, `ActiveDiskPaxosProtocol`, `ActiveDiskPaxosDriver` | The Active Disk Paxos core. The rules of the paper's ranked register hold: a read raises the read rank, a write needs no higher read rank and no equal or higher write rank. A higher read rank aborts a lower write, a retried write is not applied twice, and a survey that disagrees falls back to the ranked read. A settled higher rank refreshes the attempt at once, an unsettled one aborts it, and the refreshes stop at their cap. A retry after a backoff catches up with a competitor that keeps the key busy, once per backoff. With a slow replica, the landing prediction keeps every operation at two rounds, and a write tag is above the handle's last one. Randomized schedules on 1, 3 and 5 replicas, with requests landing after their round closed, linearize. A single node reads back its writes, through the blocking and the asynchronous forms and the fast read. |
| `examples/protocols/tests/disk_paxos_test.cpp` | `DiskPaxosRules`, `DiskPaxosProtocol`, `DiskPaxosDriver` | The Disk Paxos core of the project's bonus. A higher ballot aborts, APPLY absorbs an older write, and the quorum is the majority. A lone operation takes two phases of a write round and a read round, a higher ballot aborts a lower one, and the own block is among the blocks seen. Randomized schedules on 1, 3 and 5 disks with 2 and 3 clients, with writes landing after their round closed, linearize. A single node reads back its writes; against another client's block that holds a higher ballot, its first ballot aborts and the retry reads that block's write. A batch the engine refuses ends the operation and frees the handle. |
| `examples/protocols/tests/abd_classic_test.cpp` | `AbdClassicProtocol`, `AbdClassicWire`, `AbdClassicRank`, `AbdClassicServing`, `AbdClassicDump` | The classic core through hand-built and randomized schedules, which linearize. The magic pair of its wire is not the library's. The order sorts by the pair of IP and port. The replica set is the prefix of the peer list. The dump is the YCSB CSV format. |
| `examples/protocols/tests/abd_split_test.cpp` | `AbdSplitRules`, `AbdSplitMessage`, `AbdSplitOneSided` | The two single-plane renditions. The three renditions agree on the rules. The CAS word packs like the canonical one. The cluster cap message is the same in both cores. A single node reads back its writes on the message plane. The one-sided constructor gates without RDMA. |
| `examples/protocols/tests/abd_test.cpp` | `AbdCasWord`, `AbdRules`, `AbdProtocol`, `AbdDriver` | The canonical core. The packing of the word round-trips. A CAS is done on a swap or on obsolescence. The write-back prevents a new-old inversion, concurrent writers converge and randomized schedules linearize. A single node reads back its writes. A moved-from handle is inert. |
| `examples/protocols/tests/args_test.cpp` | `DemoArgs` | The shared parsers of the examples: peers, backend names, isolation levels, the local index, counts, numbers and lists. The mode word of the two CAS-ABD programs. The `fatal:` line of a library error and of any other exception. |
| `examples/protocols/tests/register_create_test.cpp` | `RegisterCreate` | The register handle. Value types have unique object representations. A single node serves its own slots. A duplicate name throws. A forced one-sided plane without RDMA throws, and the one-sided plane rejects values that are not a word. |
| `examples/protocols/tests/fd_register_test.cpp` | `FdRegisterPull`, `FdRegisterPlane` | The pull rule of the register plane: the same value twice or a failed read is a suspicion. A tick with the batch open is skipped and counted. |
| `examples/protocols/tests/fd_core_test.cpp` | `FdVariantTable`, `FdRecordShapes` | The variant table of `fd`: twenty-four rows with distinct flag sets, four of them on the register plane. An unknown combination has no row, and an unknown flag throws `std::invalid_argument`. The record shapes each variant prints. |
| `examples/protocols/tests/ready_test.cpp` | `Ready` | The readiness handshake of the demos. The sender waits for the receiver's announce, and the receiver stops when done. An announce nobody answers ends at the budget. |
| `examples/protocols/tests/ukharon_test.cpp` | `UkharonRing`, `UkharonState`, `UkharonFreeze`, `UkharonProbe`, `UkharonAlive` | The core of the detectors: the neighbours on the ring, the fresh state, the freeze rule, the probe sample and aliveness. |
| `examples/protocols/tests/vr_test.cpp` | `VrCore`, `VrCoreSlowPath`, `VrMultiClient`, `VrFlags` | The VR core. The commit cascades in order only. A PREPARE has three answers. The window covers every client in flight. The dedup, the reorder buffer and the summary's percentiles. The merge rule takes the largest last normal view, then the largest op. The flags: `--unicast` is the loop, and the default is the group, not the broadcast. |
| `examples/protocols/tests/vr_view_change_test.cpp` | `VrViewChange` | The view change of VR. The backups elect the next primary when the primary falls silent. A stale view-change message is ignored. A request at a backup is dropped and the retry finds the primary. A primary dead before the first request is replaced. The installed view replaces a longer log. A lagging merger fetches the entries it missed, and a duplicate applies nothing twice. A demoted primary applies what commits after the log it wrote as primary. |
| `examples/clean/tests/clean_abd_test.cpp`, `examples/clean/tests/clean_vr_test.cpp`, `examples/clean/tests/clean_fd_test.cpp` | `CleanAbd`, `CleanVr`, `CleanFd` | The short programs under `examples/clean/`. In ABD a write then a read returns the value, and a read after a quiet write is fast. Its constructor throws `std::runtime_error` for the `AUTO` plane. In VR a request commits on the PREPARE_OK quorum, and a retransmitted request is answered from the client table. The detectors freeze a predecessor whose counter did not advance. A full timeout past the last heartbeat is one false positive. |
