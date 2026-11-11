# Cluster & systems

!!! info "Source of truth"
    [`include/system/cluster.h`](https://github.com/swystems/commpass/blob/main/include/system/cluster.h),
    [`include/system/system.h`](https://github.com/swystems/commpass/blob/main/include/system/system.h),
    [`include/system/record.h`](https://github.com/swystems/commpass/blob/main/include/system/record.h),
    [`include/system/peer_list.h`](https://github.com/swystems/commpass/blob/main/include/system/peer_list.h),
    [`include/system/index.h`](https://github.com/swystems/commpass/blob/main/include/system/index.h),
    [`include/system/nic/network_interface.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/network_interface.h),
    [`src/system/`](https://github.com/swystems/commpass/tree/main/src/system),
    [`include/discovery/`](https://github.com/swystems/commpass/tree/main/include/discovery),
    [`src/discovery/`](https://github.com/swystems/commpass/tree/main/src/discovery),
    [`include/net/oob_header.h`](https://github.com/swystems/commpass/blob/main/include/net/oob_header.h),
    [`include/utils/constants.h`](https://github.com/swystems/commpass/blob/main/include/utils/constants.h),
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)
    (the constructor's bootstrap sequence).

## Type hierarchy

```text
        commpass::system::System          (abstract: one node, local or remote)
                ▲
                │ inherits
        ┌───────┴───────┐
   LocalSystem       RemoteSystem
   (current host)    (peer info exchanged at discovery)
```

`System` is one node of the cluster: the interface it runs on, the XDP support
of its kernel, its role and its port. It is not serialised itself. What travels
is the [`DiscoveryRecord`](serialization.md#discoveryrecord), built from the
`LocalSystem` and read into a `RemoteSystem` on the peer.

| Class          | Lives where               | Notable fields / methods |
|----------------|---------------------------|--------------------------|
| `System`       | `include/system/system.h` | `interface()`, `is_xdp_supported()`, `is_af_xdp_supported()`, `name()`, `role()` / `set_role(role)`, `port()` / `set_port(port)`, `afxdp_queues()`. The role is the [membership role](../programming-model/registers.md#membership-roles); the role and the port ride the record. |
| `LocalSystem`  | same                      | Describes the one interface it is given; no other interface of the host is touched, and an empty name is refused (`ConfigError`, `invalid-option`). `describe(name)` describes another interface on request, once. `kernel()` is the running kernel. `is_xdp_supported()` and `is_af_xdp_supported()` are libbpf probes, run once and cached. The XDP attach probe is the facade's, run when a decision needs it. |
| `RemoteSystem` | same                      | Adds `position()`, the [one per-remote key](#positions-the-one-per-remote-key), assigned by `Cluster::add_remote`; `reachable()` / `set_reachable(flag)`; `arena_geometry()`, what the RDMA blob of the peer advertised. |

## Cluster

```cpp
class Cluster {
  template<typename... LocalSystemArgs>
  explicit Cluster(LocalSystemArgs &&...args);               // the local system, from the interface name

  // the positions: assigned once, from the resolved peer list, before discovery
  void                         assign_positions(std::span<const Peer> peers);
  std::size_t                  size() const noexcept;        // positions, self included; 1 for a single node
  net::Position                self() const noexcept;
  std::vector<net::Position>   peers() const;                // every position but self, ascending
  const Peer                  &peer_entry(net::Position position) const;   // the list's name and endpoint at a position
  net::Position                position(const std::string &name) const;
  std::optional<net::Position> list_position(const net::IpAddress &address, std::uint16_t port) const noexcept;

  // the discovered remotes
  void add_remote(RemoteSystem &&remote);                    // placed at its endpoint's position
  const RemoteSystem          &remote(net::Position position) const;        // throws LogicError (unknown-position)
  const RemoteSystem          *find_remote(net::Position position) const noexcept;   // nullptr in the same cases
  std::optional<net::Position> discovered_position(const net::IpAddress &address, std::uint16_t port) const noexcept;
  std::span<const RemoteSystem> remotes() const noexcept;    // in position order
  const RemoteSystem          &remote(const std::string &name) const;

  const LocalSystem  &local() const;
        LocalSystem  &local();

  // the record discovery sent, blobs included: what an exchange round answers a late hello with
  void set_local_record(const std::array<std::uint8_t, DiscoveryRecord::SIZE> &record);
  const std::optional<std::array<std::uint8_t, DiscoveryRecord::SIZE>> &local_record() const noexcept;

  // the per-round budget of discovery::exchange; nullopt (the default) waits forever
  Cluster &set_bootstrap_timeout(std::optional<std::chrono::milliseconds> timeout) noexcept;
  std::optional<std::chrono::milliseconds> bootstrap_timeout() const noexcept;
};
```

`Cluster` is the registry the `Commpass` instance owns. The local system is
constructed first, from the interface name `init` is given. The positions are
assigned next, from the resolved peer list, and the remotes appear during
discovery. `Cluster` has its copy and move constructors deleted.

**A sender is an (ip, port) tuple**, not an IP. A peer is a *process*, and
several of them can sit behind one IP (see
[Peer addresses](../programming-model/lifecycle.md#peer-addresses)). The port
is the one the process bound: its record advertises it as `System::port`.
Discovery refuses a record whose port differs from the source port of the
datagram carrying it. The UDP and AF_XDP receive paths resolve the tuple with
`discovered_position(ip, port)`, which returns `nullopt` for an unknown one. A
datagram from an unknown tuple is counted as foreign and dropped, never thrown
on. There is no lookup by IP alone: two processes behind one IP would be one
key.

The lookups say where they look and whether they throw. `peer_entry(p)` is the
entry of the peer list at a position, its name and endpoint, known before
discovery. `list_position(ip, port)` is the position of an endpoint in the
list, or `nullopt`. `position(name)` is the position of the entry with that
name. `remote(p)` is the discovered remote at a position, `find_remote(p)` the
same without the throw, `remote(name)` the discovered remote with that name.

!!! warning "Do not `catch` around a lookup"
    Every lookup that misses throws `LogicError` (`unknown-position`):
    `remote(p)`, `remote(name)`, `position(name)` and `peer_entry(p)`. Code
    that wants to ask rather than catch uses `find_remote(p)`,
    `discovered_position(ip, port)` or `list_position(ip, port)`: a foreign
    datagram must never throw out of a receive path or a bootstrap loop.

Which backend a node supports is the registry's question, not the cluster's.
Its entries probe each `System`, local or built from a record, and decide
whether a cluster is addressable (see
[Backends → The backend kind and the registry](../programming-model/backends.md#the-backend-kind-and-the-registry)).

`discovery::exchange` (`include/discovery/bootstrap.h`) is the round the RDMA
contexts run after discovery to trade queue-pair numbers and keys. It is the
**same** flag=0 initial / flag=1 reply round as discovery: one implementation,
`discovery::run_round`, in two configurations (see
[Discovery protocol](#discovery-protocol)). The callback fires exactly once per
peer, however many datagrams the peer sends. The dedup keys on the (ip, port)
tuple of the peer: an IP-keyed set would count two co-hosted processes once,
and the round could never see every peer answer. Application code does not
normally call it.

Like discovery, it runs on the identity port of this process
(`local().port()`) and addresses each peer at its own `RemoteSystem::port()`.
The phase byte of the `OobHeader`, not a second well-known port, keeps the two
bootstrap phases from reading each other's datagrams.

It is **not** a single-shot handshake. Like discovery it re-sends its initial
every `constants::BOOTSTRAP_RETRANSMIT` (150 ms) to the peers that have not
answered. It also answers a late `DISCOVERY` hello from a known peer with the
record discovery sent, as a flag=1 reply. A process that has left discovery can
never be reached by that phase again. Without the answer, a peer still
finishing discovery would re-send into silence while everyone here waits for an
exchange initial it sends only once discovery completes. See
[Lifecycle → Retransmission](../programming-model/lifecycle.md#retransmission)
for the full rules: clock-driven ticks, why duplicates are harmless, and the
one thing a tick never does, which is throw.

By default the round waits **forever** for a peer that never answers.
`Cluster::set_bootstrap_timeout` bounds it; the `Commpass` constructor calls it
once with [`Options::bootstrap_timeout`](../api.md#init). The option cannot
reach the round any other way: the RDMA contexts that call
`discovery::exchange` are handed a `Cluster` and never see the `Options`. The
budget is **per round**: every call gets the full value, measured from its own
start, so a bring-up with two live rounds may spend twice it. On expiry the
round throws `EnvironmentError` (`peer-unreachable`) with "Bootstrap timed out
after N ms: still missing name(ip:port), …", listing the peers that never
answered. The discovery round throws the same code with the same message
shape. A round that has heard every peer when the deadline expires leaves
instead, with the warning on the peers that never confirmed. The deadline is
checked only when the receive wakes, so expiry can be up to one
`BOOTSTRAP_RETRANSMIT` late.

!!! warning "Rounds are told apart only by payload size"
    Every `discovery::exchange` round speaks the same phase byte, so a
    straggling reply from an earlier round is refused only by the length
    check. The two live rounds of the RDMA bootstrap therefore use different
    payload sizes: 16 bytes (`UcHandshake`,
    `src/backends/rdma/context/uc_context.cpp`) and 20 (`ReadHandshake`,
    `src/backends/rdma/read_channel.cpp`). A third, dormant round reserves 4:
    the UD queue-pair number exchange in
    `src/backends/rdma/context/ud_context.cpp`; `UDContext` is instantiated
    nowhere. The three sizes are the constants of
    `include/backends/rdma/context/base_context.h`, asserted distinct there
    and against each struct where it is defined. A new round, or a struct that
    grows, must not reuse one.

!!! warning "The identity port must be free while it runs"
    `discovery::exchange` binds that port for the duration of the call.
    Discovery has closed its socket by then, and the only callers are the RDMA
    contexts, whose backend owns no UDP socket. Calling it while a
    `udp::Backend` is alive throws `EnvironmentError` (`socket-setup`) "Failed
    to bind socket": that backend holds the identity port for the lifetime of
    the instance. The failure is immediate and loud by design; there is no
    fallback port.

The vector overload takes **one payload per position**: `data.size()` is
`cluster.size()`, slot `p` is what the peer at position `p` receives, and the
slot of self is unused. The single-payload form sends the same bytes to
everyone; any other count throws `LogicError` (`bad-argument`). Callers fill
the vector by walking `remotes()` and writing at `position().index()`. The UC
handshake in `src/backends/rdma/context/uc_context.cpp` and the READ-channel
round in `src/backends/rdma/read_channel.cpp` build their queue pairs under the
same subscript, so slot `p` advertises the pair built for peer `p`.

## Positions: the one per-remote key

A node's **position** is the index of its entry in the peer list sorted by
(IPv4 address, UDP port), self included (`net::Position`, a 16-bit value).
Every node is handed the same list, so every node computes the same number for
every peer. `Cluster::assign_positions` does it once, in the `Commpass`
constructor, before discovery; `add_remote` places each discovered record at
the position of its endpoint. The position is the subscript of *every*
per-remote table in the framework, each sized `cluster.size()` with the slot
of self unused:

| Table                                                                     | Owner                                    |
|---------------------------------------------------------------------------|------------------------------------------|
| `discovery::exchange` per-position payload slots                          | the round (`src/discovery/bootstrap.cpp`) |
| UC queue pairs, remote rkeys, remote landing-area addresses               | `rdma::UCContext`                        |
| UD address handles and remote queue-pair numbers (`m_remote_info`)        | `rdma::UDContext`                        |
| RC read queue pairs, advertised atomic planes                             | `rdma::ReadChannel`                      |
| One-sided landing rings (one ring per target position)                    | `rdma::Backend`                          |
| Quorum sender tally                                                       | `actions::Quorum`                        |
| The register engine's member tables (the member rank *is* the position)   | `registers::Engine`                      |
| The XDP quorum bitmap (the frame header's position, checked against its endpoint by `sender_is_member`) | `xdp::gen::snippets` |

`RemoteSystem::position()` is the record's own copy of the number. `remote(p)`
throws `LogicError` (`unknown-position`, "cluster: no discovered peer at
position …") for self, a position outside the cluster or one discovery has not
filled yet. `find_remote(p)` returns `nullptr` in the same cases, for the hot
path. `discovered_position(ip, port)` is how the UDP and AF_XDP receive paths
resolve the sender: a frame whose header names another position is counted as
foreign and dropped.

A position is the same on every node and depends on nothing a process did
before, the order in which the remotes were discovered included.

### A peer's failure is a state: `reachable()` {#reachable}

`remote(p).reachable()` is a flag per remote, `true` until something names the
peer dead. What sets it:

| Setter | When |
|---|---|
| the RDMA backend (`Stats::unreachable_marks` counts the flips) | a send or re-send completion with an error status on the UC pair of the peer. On its RC pair, a one-sided verb's or a passive read's completion with an error status. |
| the register engine (`give_up`) | a replica silent past the register's bound, `give_up_after` × `retransmit`; the engine's mark is taken back by the next frame of the replica (`note_alive`) |
| the application, `remote(p).set_reachable(bool)` | a failure detector's verdict, or a recovery it decided to trust |

What never sets it: a UC send to a dead peer completes as a success (UC has no
acknowledgement), and the UDP and AF_XDP backends have no signal at all. On the
message plane alone the flag is the engine's or the application's to set. A
mark the RDMA backend or the application made is never cleared by the library
(crash-stop); the engine clears only its own. The one reader inside the library
is the register engine. A batch that cannot reach its quorum without an
unreachable replica fails at once with `EnvironmentError` (`peer-unreachable`),
on both planes, instead of retransmitting to its deadline. See
[Registers → Failure semantics](../programming-model/registers.md#failure-semantics).
The flag is an atomic the cluster hands out through its `const` remotes, so a
completion on the loop thread or the application on any thread may set it.

## Discovery protocol

Both bootstrap phases, node discovery and the `discovery::exchange` rounds the
RDMA contexts run after it, are **one implementation**: `discovery::run_round`
in
[`include/discovery/round.h`](https://github.com/swystems/commpass/blob/main/include/discovery/round.h)
/ [`src/discovery/round.cpp`](https://github.com/swystems/commpass/blob/main/src/discovery/round.cpp).
It is the retransmitting request/reply loop, with two configurations in
[`include/discovery/bootstrap.h`](https://github.com/swystems/commpass/blob/main/include/discovery/bootstrap.h).
One loop means the two phases cannot drift apart.

| | `discovery::discover` | `discovery::exchange` |
|---|---|---|
| phase byte | `DISCOVERY` | `EXCHANGE` |
| outgoing payload | the local [`DiscoveryRecord`](serialization.md#discoveryrecord), to every listed peer that is not self | one payload for every peer, or one per position |
| expected reply size | `DiscoveryRecord::SIZE` (85 bytes) | the size of the outgoing payload (both ends send the same shape) |
| late-hello reply | none (the round itself answers every hello) | the record discovery sent (`Cluster::local_record`, blobs included): a `DISCOVERY` flag=0 from a round peer is answered as discovery would have. The UDP data socket answers the same way after the rounds (`discovery::answer_late_hello`). |
| accepting a payload | `DiscoveryRecord::read`, the checks of step 4 below, `to_remote` through the capability hooks of the backends, `add_remote` once. A bad record, port or address keeps the peer pending. | the caller's callback, once per peer |
| who runs it | the `Commpass` constructor, after the peer list is resolved | the RDMA contexts: the UC handshake, the READ channel's keys, the UD queue-pair number round |

The whole path runs on **one UDP port per process**: `Options::port`,
defaulting to `DEFAULT_PORT = 13254` from
[`include/utils/constants.h`](https://github.com/swystems/commpass/blob/main/include/utils/constants.h).
The UDP backend then binds that same port for its data plane. There is no
second well-known port: a *fixed* one is one port per host, and two co-hosted
processes would collide on it.

Every bootstrap datagram is wrapped in the 8-byte `OobHeader` defined in
[`include/net/oob_header.h`](https://github.com/swystems/commpass/blob/main/include/net/oob_header.h):
the magic, the version, the phase and the initial/reply flag. See
[Serialization → The out-of-band header](serialization.md#the-out-of-band-header)
for the wire layout. The header protects against stray packets from other
processes on the same port, drift between binaries, and cross-phase
contamination on the same socket. With both phases sharing one port, **the
phase byte is the only thing keeping them apart**: each round accepts its own
phase and drops the other. The data plane tells a frame from a bootstrap
datagram by the first byte. Every receive path drops a datagram bearing a
valid header of *either* phase as a straggler, never passing it to a routine
(see [Backends → UDP](backends.md#udp)).

The round, as `discovery::discover` configures it:

1. Bind a UDP socket on `Options::port`, the port of this process, to the
   interface this node runs on (`SO_BINDTODEVICE`).
2. The constructor has parsed each `RemoteNodesList` entry as `name=ip[:port]`
   (`system::resolve_peer_list`) and marked the one whose (ip, port) tuple is
   ours. That entry only names the local system, and a list without it is
   refused (`ConfigError`, `peer-list-without-self`); a list naming one
   (ip, port) twice is refused too (`ConfigError`, `invalid-address`). Send
   every other entry the local
   [`DiscoveryRecord`](serialization.md#discoveryrecord) as a flag=0 message,
   addressed to *its* port. The record carries the role, the port, the
   position this node computed for itself, the MAC, the IP, the XDP support
   and the two kernel flags. One capability blob per backend that has one
   follows.
3. On a flag=0 message from a peer, reply with the same record as a flag=1
   message, to the source port of the datagram. The first datagram from a
   peer this node has not replied to yet is answered the same way even when
   it is a flag=1. A peer may first hear this node through a reply: its copy
   of the hello was lost, or arrived before it bound. Without the answer it
   would have no reason to send the confirmation of step 5.
4. On *any* message from a peer, flag=0 or flag=1, offer its payload to the
   acceptor of the configuration, which adds the peer to the cluster **at
   most once per peer**. Each peer sends us up to two datagrams, its own
   initial and a reply to ours, plus a copy of either per retransmit tick that
   crossed on the wire. The dedup keys on the (ip, port) tuple and keeps the
   remotes exactly `N - 1`: the peer count the exchange rounds rely on. A
   record that fails to parse (another version, a blob running past the area)
   is logged once per peer at ERROR and leaves the peer pending. A record
   advertising a port or address other than its datagram's source is dropped
   with a debug line; the peer stays pending, so a corrected record lands.
   Without the address check a record naming another entry's address would be
   placed at that entry's position. A record whose `position` is not the one
   this node's list gives the sender's endpoint throws `ConfigError`
   (`peer-list-mismatch`). The two nodes were given different
   peer lists, and every per-peer table would disagree. A capability blob a
   backend's hook refuses (`ConfigError`, `peer-record`) leaves the peer
   pending, logged once: a corrected record still lands on its next datagram.
5. Re-send the initial every `constants::BOOTSTRAP_RETRANSMIT` (150 ms) to
   every peer not yet **settled**: not accepted yet, or accepted but not yet
   **confirmed**. A flag=1 from a peer answers a datagram of this node, so it
   proves the peer holds this node's record. Block while fewer than `N - 1`
   peers are present *and* confirmed: forever by default, or for
   `Options::bootstrap_timeout` when it is set (see
   [Lifecycle → Retransmission](../programming-model/lifecycle.md#retransmission)).
   When the last peer is heard and some have not confirmed, they are asked
   again at once. A peer that never confirms is given up after
   `constants::BOOTSTRAP_LINGER_TICKS` (7) ticks from the last peer heard,
   about a second, with a WARNING naming it. A round that is done keeps its
   socket for `constants::BOOTSTRAP_LEAVE_GRACE` (5 ms) and answers the hellos
   of known peers that arrive meanwhile. A round that left on hearing everyone
   could never answer the re-sent hello of a peer that had heard nothing from
   it; that peer would re-send for ever. A tick never
   throws; a streak of `constants::BOOTSTRAP_SEND_FAILURE_TICKS` (10) ticks in
   which every send failed is logged once at ERROR.

The protocol is symmetric: every node runs the same code, so the order in which
peers come up does not matter. The tests of the round are
`tests/unit/discovery/bootstrap_round_test.cpp`: two processes over the
loopback, plus raw datagrams for what a peer of this library never sends. They
cover:

- a reply of the wrong size, or an oversized one, dropped and named by the
  deadline;
- a late discovery hello, answered with the record;
- a rejected payload, which keeps the peer pending;
- a peer that heard nothing and re-sends, asked again and answered before the
  round leaves;
- a peer that never confirms, given up on after the linger ticks;
- a confirmed round, which leaves at once;
- a hello arriving right behind the reply that completed the round, answered
  before the round leaves;
- a signal interrupting the receive, which does not end the round;
- a payload count that matches no peer count, refused by `exchange`.

!!! warning "Blocking, by design"
    Discovery never gives up unless `Options::bootstrap_timeout` says so. If
    a peer is unreachable, the local node waits for it to come online, and
    the retransmit tick keeps asking. Correctness depends on every listed
    peer eventually starting.

## NetworkInterface

`include/system/nic/network_interface.h` holds the per-interface
introspection: `ifindex()`, the MAC address, the default IP, the XDP support,
the RDMA port behind the interface and the ethtool features. A remote's
interface is built from the record (`NetworkInterface::remote`: the MAC, the IP
and the XDP support). The RDMA capability blob then adds the port, the atomic
flag and the active-Ethernet flag. It has no index and no name: `ifindex()` is
0 and `name()` throws. The `discover` example dumps the interesting fields:

```cpp
print_info("Local system", instance.local_system().name(), instance.local_system());
std::cout << "  Position: " << instance.cluster().self().value << " of " << instance.cluster().size() << '\n';
for (const auto &node : instance.cluster().remotes()) {
  print_info("Remote system", node.name(), node);
  std::cout << "  Position: " << node.position().value << '\n';
}
```

The per-interface [`xdp::Dispatcher`](xdp.md) the kernel-side sub-programs
attach into is the facade's (`Commpass::xdp_dispatcher()`), not the
interface's. It is one program per NIC, shared by the kernel-side routines and
the AF_XDP socket, attached on the first call.

## Index

[`include/system/index.h`](https://github.com/swystems/commpass/blob/main/include/system/index.h)
defines `Index`: two `unordered_map`s of the *discovered* remotes, keyed by
`name` and by the (IP, port) endpoint, each mapping to the `net::Position` of
the remote. The endpoint key is `endpoint_key(ip, port)` from
`include/system/peer_list.h`, the 48-bit packing every tuple-keyed table of
the framework shares. `Cluster::add_remote` fills both maps; `remote(name)` and
`discovered_position(ip, port)` read them. There is no map by IP alone, which
would collapse two processes on one host, and no GID map: the RDMA backend
keeps its own queue-pair tables by position.

## Threading notes

- Discovery runs on the calling thread, inside `Commpass::init`, and blocks.
- `Cluster::add_remote` is **not synchronised** and is called only inside
  `discovery::discover`. After `init` returns, the remotes (kept in position
  order) and the `Index` beside them are not mutated, so a reference into
  `remotes()` stays valid for the life of the instance. The one thing that
  changes on a remote afterwards is its `reachable` flag, an atomic.
- `discovery::discover` sets the name of the peer on the remote before
  `add_remote` places it at its position.
- If you call `discovery::exchange` outside `init`, you must serialise the
  calls yourself: it sends and receives synchronously but does not guard
  concurrent calls.
