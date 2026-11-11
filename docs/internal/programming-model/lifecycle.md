# Lifecycle

!!! info "Source of truth"
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h),
    [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)
    (`init`, `run`, `stop`),
    [`include/system/peer_list.h`](https://github.com/swystems/commpass/blob/main/include/system/peer_list.h)
    (the peer list),
    [`include/system/cluster.h`](https://github.com/swystems/commpass/blob/main/include/system/cluster.h),
    [`include/discovery/bootstrap.h`](https://github.com/swystems/commpass/blob/main/include/discovery/bootstrap.h)
    and [`include/discovery/round.h`](https://github.com/swystems/commpass/blob/main/include/discovery/round.h)
    (the bootstrap round),
    [`include/backends/registry.h`](https://github.com/swystems/commpass/blob/main/include/backends/registry.h)
    (the choice),
    [`include/utils/constants.h`](https://github.com/swystems/commpass/blob/main/include/utils/constants.h)
    (the timings).

A commpass program has three phases: **init**, **register**, **run**.

## Init

```cpp
static Commpass init(const std::string &default_interface,
                     const RemoteNodesList &remote_nodes = {},
                     const Options &options = {});
```

`init` creates a `Commpass` instance. It describes the local system on
`default_interface`, discovers the peers when a list is given, and selects the
network backend.

| Parameter            | Type                                                | Notes                                                                                       |
|----------------------|-----------------------------------------------------|---------------------------------------------------------------------------------------------|
| `default_interface`  | `std::string`                                       | The NIC name, e.g. `"eth0"`. Use `"lo"` for a single node. An empty name is refused: `ConfigError` (`invalid-option`). A name no interface has: `EnvironmentError` (`no-interface`). Only this interface is described; the host's others are not touched. |
| `remote_nodes`       | `RemoteNodesList`, a `std::vector<std::pair<std::string, std::string>>` | One `(name, ip[:port])` pair per node of the cluster, this node included. Empty for a single node. See [Peer addresses](#peer-addresses). |
| `options`            | `Commpass::Options`                                 | Every field is optional: the backend, the log level, the system configuration, the role, the port, the buffers, the multicast choices, the grace, the bootstrap timeout. [System configuration](system-configuration.md) lists them with their defaults, as does [API Reference → `init`](../api.md#init). See also [Backends → Override](backends.md#override) and [Registers → Membership roles](registers.md#membership-roles). |

The tests `Unprivileged.AnEmptyInterfaceNameIsRefusedByCode`,
`Unprivileged.AnUnknownInterfaceNameIsRefusedByCode` and
`Unprivileged.AnotherInterfaceIsDescribedOnRequestAndOnce` pin the first row.

### What `init` does, in order

1. A backend that `Options::backend` names, and whose registry entry says `one_process_per_host`, is checked against the list. A list naming one host twice is refused: `ConfigError` (`one-process-per-host`). This runs before anything privileged. None of the shipped kinds sets the flag; a plug-in that owns its interface does.
2. `Options::port` of `0` is refused: `ConfigError` (`invalid-option`). Port 0 is not an identity: `bind(2)` would pick an ephemeral port while the record advertised 0.
3. The backend table is sealed (`Registry::seal`). From here the table's ids are what this node's record carries, so a backend registered later would be one its peers never heard of.
4. `Options::log_level` is applied, before anything else (`SingleNode.LogLevelOptionApplies`).
5. `Options::udp_multicast_group` outside 224.0.0.0/4 is refused: `ConfigError` (`udp-multicast-group`). This runs before anything is built, the single-node return included.
6. The local system is described on `default_interface`.
7. Every queue of `Options::system.queues` is checked against the NIC's RX queue count. A queue the NIC lacks is refused: `ConfigError` (`queues`). A NIC whose count is unknown is not checked, with a debug line (`Configuration.SeveralQueuesAreCheckedAgainstTheNicNotCounted`).
8. The loop takes `Options::balanced_grace` (`Unprivileged.TheBalancedGraceIsPlumbedFromTheOptions`).
9. The role and the port are recorded on the local system, and the bootstrap timeout on the cluster (`Cluster::set_bootstrap_timeout`). Both happen before the single-node return and before discovery: the record carries the first two, and a single node still reports its role.
10. A single node returns here. It has no backend.
11. The XDP probe runs when AF_XDP is a candidate (below).
12. The peer list is resolved against this process's (IP, port) by `system::resolve_peer_list`. The positions are assigned (`Cluster::assign_positions`) and this node takes the name of its entry.
13. [Discovery](#discovery) runs.
14. The backend is chosen and constructed ([Backend selection](#backend-selection)).

### Privilege

`init` needs no root for a single node without kernel-side routines, nor for a
program whose backend is UDP or RDMA. The one step that needs it is the XDP
probe of `default_interface` (`xdp::probe_support`): an attach and a detach of
a trivial program. It runs only when a decision needs its result:

- At `init`, before discovery, so the record carries it, when peers exist and
  AF_XDP is a candidate. AF_XDP is a candidate when `Options::backend` is
  `AFXDP`, or when it is unset and this process may attach XDP programs.
  `xdp::may_attach` reads the effective capabilities: CAP_NET_ADMIN with
  CAP_BPF or CAP_SYS_ADMIN, which root has. A user without the privilege and
  an unset backend runs over UDP or RDMA, and `init` says so at INFO. A user
  who asks for AF_XDP without the privilege gets the probe's
  `EnvironmentError` (`xdp-attach`).
- At the first kernel-side registration, at `xdp_dispatcher()`, or at
  `is_kernel_action_supported()`. The last returns `false` without probing on
  a process that cannot load XDP programs, and on an instance whose backend
  has no offload plane (RDMA).

The tests `Unprivileged.ASingleNodeOverUdpNeedsNoRoot` and
`Unprivileged.TwoUdpInstancesInOneProcessExchangeAFrame` run as the user and
check that the interface is never probed.

The result is cached per interface per process (`xdp::probe_support`), so a
second instance on the same interface reads it. `LocalSystem::describe(name)`
describes another interface of the host on request, once, for a program that
needs it. `LocalSystem::kernel()` is read without privilege. Several instances
may live in one process when each binds its own port. The logger's level is an
atomic the last `init` sets. The probe's cache and the XDP dispatcher
(`xdp::Dispatcher::shared`) are shared per interface.

### Peer addresses

A node is identified by the **(IP, UDP port) tuple** of its process, not by
its IP. Several commpass processes can run on one host, and the port each
bound is what tells them apart. A peer-list entry therefore takes an optional
port:

```
name=10.0.0.1          # port omitted -> constants::DEFAULT_PORT (13254)
name=10.0.0.1:13300    # this process listens on 13300
```

The port a process binds comes from `Options::port` (default `DEFAULT_PORT`).
It is recorded on the local system before the discovery record is built, and
rides that record to every peer. A list written for one process per host omits
every port and needs no change.

`system::parse_endpoint` refuses a malformed entry at parse time with
`ConfigError` (`invalid-address`): a non-numeric port, port `0`, a port past
65535, or an address that is not IPv4. Two entries with the same (IP, port)
are refused the same way. The tuple is the identity every table keys on, so a
repeated entry would collapse into one peer while the round waited for the
count the list declared. Names are not checked.

A list that names no entry of this process is refused: `ConfigError`
(`peer-list-without-self`), the message carrying the tuple to compare against.
Such a process's hellos would leave from a port no peer listed, and the cluster
would wait forever. The usual cause is a missing `:port` on this node's own
entry.

The list sorted by (IP, port), ascending, gives every node its position: the
index of its entry, self included (`system::order_by_endpoint`). Every node
computes the same positions from the same list, before discovery, so a record
lands at the position of its endpoint. `Cluster::peer_entry(position)` is the
list's entry at a position; `Cluster::list_position(ip, port)` the position of
an endpoint. The tests `ClusterPosition.PositionsComeFromTheListNotFromDiscoveryOrder`,
`MultiProcIdentity.SelfFilterMatchesTheTupleNotTheIp`,
`MultiProcIdentity.DuplicateEndpointIsRefused`,
`MultiProcIdentity.PeerListWithoutASelfEntryIsRefused`,
`MultiProcIdentity.MalformedPeerAddressThrows` and
`MultiProcIdentity.ZeroPortIsRefused` pin these rules.

Two processes on one host appear as **two entries with the same IP and
different ports**, each naming its own process. UDP and RDMA address such a
cluster. AF_XDP addresses it only when both processes carry steered, disjoint
queue sets: one process per queue set, decided from the records after
discovery (see [Backends → AF_XDP](../internals/backends.md#af_xdp)).

### Discovery

When `remote_nodes` is non-empty, `init` runs `discovery::discover`. It is one
configuration of the bootstrap round, `discovery::run_round`. The RDMA exchange
rounds after it, `discovery::exchange`, are the other configuration. One
implementation serves both phases (see
[Cluster → Discovery protocol](../internals/cluster.md#discovery-protocol)).

1. The local node builds its record and keeps it on the cluster (`Cluster::local_record`). The round binds the interface (`SO_BINDTODEVICE`) and `Options::port`. It sends the record to every listed peer's (ip, port). The entry whose tuple equals the local one is self and is skipped.
2. Each peer replies with its own [`DiscoveryRecord`](../internals/serialization.md#discoveryrecord). The record names the node: its membership role (`Options::role`, see [Registers → Membership roles](registers.md#membership-roles)), the UDP port its process listens on, and the position it computed for itself. It carries its MAC, its IP, its XDP support and two kernel flags (XDP programs, AF_XDP sockets). Then one capability blob per backend that has one. RDMA's blob carries its port, two flags (atomics, the link layer) and the arena geometry; AF_XDP's carries its queue set. Every node thus knows every peer's role, and the register engine derives the same replica set everywhere. A record whose position is not the one this node's list gives that peer makes `init` throw `ConfigError` (`peer-list-mismatch`). The two nodes were given different lists (`PeerListMismatch.APeerWithAnotherListIsRefusedByCode`).
3. Every `constants::BOOTSTRAP_RETRANSMIT` (150 ms), the datagram of step 1 is **re-sent to every peer not yet settled**: not heard yet, or heard but not yet *confirmed*. A reply (`flag=1`) from a peer proves it holds this node's record. See [Retransmission](#retransmission).
4. `init` blocks while a peer has not answered and confirmed: forever by default, or up to `Options::bootstrap_timeout` when one is set. Then it proceeds to backend selection. Each peer is added to the cluster exactly once, however many datagrams it sends. A peer heard but never confirming is given up after `constants::BOOTSTRAP_LINGER_TICKS` (7) ticks counted from the last peer heard, about a second, with a WARNING naming it. A round that is done keeps its socket for `constants::BOOTSTRAP_LEAVE_GRACE` (5 ms), to answer a hello that arrives right behind the datagram that completed it.

The protocol is symmetric: every node runs the same code. A reply from peer
`X` marks `X` as discovered, whether or not the local node initiated the
exchange.

A record is checked before its peer is added, and a peer whose record fails a
check stays pending, so a corrected record still lands on its next datagram:

- A record that cannot be read is an ERROR, logged once per peer. A record of
  another `OOB_VERSION` is refused at read
  (`DiscoveryRecord.AnotherVersionIsRefused`).
- A record whose advertised port or IP differs from the source of the datagram
  is dropped with a debug log (`Discovery: <name> advertised port ... but sent
  from ...`). That guards against a process that bound one port and was told
  to advertise another, which the cluster would address on a port nothing
  listens on. It also guards against a record naming another entry's address,
  which would land at that entry's position
  (`MultiProcIdentity.ARecordAdvertisingAnotherListedIpIsDropped`).
- A capability blob a backend's parser refuses (`ConfigError`, `peer-record`)
  is an ERROR, logged once
  (`MalformedBlob.ARefusedBlobLeavesThePeerPendingUntilTheDeadline`).

#### Retransmission

Neither bootstrap phase is acknowledged and nothing above them retries, so a
datagram lost anywhere strands the **whole** cluster. Every process waits for
all of its peers, so one missing answer freezes everyone. Losses are ordinary
at scale: a receive queue overflowing under a 19-process burst, or a datagram
arriving before its peer has bound. On the RDMA path both phases share the
identity port, so a peer still in the *other* phase drops the datagram on the
`OobHeader` phase check.

The round therefore runs its receive under `SO_RCVTIMEO` and re-sends its
**initial** (`flag=0`) datagram to exactly the peers not yet settled. Those are
`system::unanswered_positions` over the peers both heard and confirmed. The
round ends when every peer has answered *and confirmed*, or when every peer
has answered and the linger is spent. It never ends on a timer alone, and a
peer that answers promptly is never re-sent to.

Hearing everyone is not enough. A node that left the round as soon as it had
heard every peer would know nothing about whether every peer had heard *it*.
A peer whose copy of this node's hello and whose reply were both lost would
re-send its hello into the silence of a node that had left, for ever. That
happens when the node's process exits (`pingpong`'s bystanders exit right
after `init`), or when it holds no listener on the identity port (the AF_XDP
and RDMA planes). An XDP attach or detach on an mlx4 NIC flaps the link for
about 100 ms, so hellos and replies are lost at the start of an AF_XDP run
there. So the round reads a peer's `flag=1`, the answer to a datagram of ours
carrying its payload, as the proof that it holds ours: the peer is
*confirmed*. The first datagram from a peer this node has not replied to yet
is answered even when it is a `flag=1`. So a peer that first hears this node
through a reply confirms too. When the last peer is heard and some have not
confirmed, they are asked again at once and at every tick. The round gives up
on a confirmation only after `constants::BOOTSTRAP_LINGER_TICKS` (7) ticks
counted from the last peer heard, about a second, past the longest blackout
met. It leaves with a WARNING at the release default level that names the
peer. That peer *may* be stranded; a peer that left confirmed while this
node's re-sent hello was in flight is not. A present peer answers within a
round trip, so the linger is paid for a peer that is gone, a link that drops
everything, or that one lost reply. A round that is done keeps its socket for
`constants::BOOTSTRAP_LEAVE_GRACE` (5 ms) to answer the hello a peer re-sends
back-to-back with the reply that completed it. So the peer that lost one reply
is confirmed too, and lingers for nothing. In the code the round is
`RoundRun`, a class local to `src/discovery/round.cpp`, one method per phase
in the order they run. Those are the initial sends, the deadline, the
retransmit tick, one datagram, the leave grace, the warning.

The tick is driven by the **clock, not by the timeout**. On a busy cluster the
socket is never idle: every peer's own retransmissions keep waking it. A loop
that re-sent only on `EAGAIN` would be the one process that never asks again,
and precisely the one everyone else is blocked on.

Retransmission alone is not enough, because a process that has **left** a
phase can never be reached by it again. So the `EXCHANGE` configuration of the
round answers a late `DISCOVERY` hello from a known peer with exactly the
datagram discovery itself would have sent. That is the same phase, the same
record, `flag=1`: nothing new on the wire. Without it, a peer still finishing
discovery re-sends into silence forever. Everyone already in the exchange
waits for the exchange initial that peer will only send once discovery
completes. The UDP data socket, which holds the identity port after the
rounds, answers the same way (`discovery::answer_late_hello`). On a UDP
cluster too, a peer that missed this node's last reply before this node left
discovery would otherwise be stranded.

Duplicates are harmless by construction, and all three reasons carry weight:

- Every `flag=0` is answered unconditionally, so a peer that already got the
  first copy simply replies again.
- Each peer is added, or its callback fired, **exactly once**: the dedup set
  is checked first. In the exchange this keeps a peer's queue pair from being
  connected twice.
- A copy that arrives after the loop has moved on is dropped by the data
  path's any-phase straggler filter (`net::is_bootstrap_straggler`) instead of
  reaching the routine chain.

**A tick never throws.** It fires in exactly the regime it exists to survive:
every process in the cluster re-sending at once. There a transient `ENOBUFS`,
or a momentary `EPERM` or `ENETUNREACH` while a link settles, is a symptom of
the burst, not a broken cluster. Aborting there would make failure *more*
likely the longer a run waits. A failed send inside a tick is counted and
repaired by the next one, about 150 ms later. The sends that still throw
`EnvironmentError` (`socket-io`, "Failed to send data") are the ones outside a
tick: the initial sends before the loop and the replies inside it. There
nothing is established yet, and a failure is a misconfiguration rather than
congestion. The late-hello answer and the immediate re-ask of an unconfirmed
peer are best effort, for the tick's reason: the peer is retransmitting
anyway.

Silence is not swallowed, though. After
`constants::BOOTSTRAP_SEND_FAILURE_TICKS` (10) **consecutive** ticks in which
*every* send failed, about 1.5 s and well past any congestion episode, the loop
logs once at **ERROR**. The line names the peers still missing and the last
`errno`. That is the case a debug line could not carry: a link that went down
mid-bootstrap or a firewall rule that appeared. Otherwise it is a silent
6.7 Hz spin, invisible at the release log level. The streak resets on the first send that
lands, so a recovered link says nothing and a relapse is reported again.

**How long the loop waits is a policy, and the default is "forever"**. Every
process waits for *all* of its peers, so a node that merely starts late is not
a failure. That is why waiting is the default.
[`Options::bootstrap_timeout`](../api.md#init) (`std::nullopt` by default)
opts into a bounded wait, which is what an unattended run wants. A mistyped
peer list or a firewall rule otherwise costs the job's whole wall clock in
silence. The budget is **per round, not cumulative**. Discovery gets the full
value, and so does *every* `discovery::exchange` round after it, each measured
from the moment that round began. Each is an independent wait for a different
set of answers, which is the simplest semantics that is still sound. On expiry
the round throws `EnvironmentError` (`peer-unreachable`), with the message
"Bootstrap timed out after N ms: still missing name(ip:port), ...", naming
exactly the peers the ticks were re-sending to. When every peer was heard and
only confirmations are missing, the deadline ends the wait instead, and the
WARNING names them. Like the tick, the deadline is only *checked* on a wakeup,
so it can fire up to one `BOOTSTRAP_RETRANSMIT` late. The check runs *before*
the tick, so an expiring loop does not spend a last re-send on peers it is
about to give up on. The option reaches `discovery::exchange` through the
`Cluster` (`Cluster::set_bootstrap_timeout`, set once at init), because the
RDMA contexts that call it never see the `Options`. The tests
`BootstrapDeadline.DiscoveryGivesUpAndNamesTheSilentPeer`,
`BootstrapDeadline.ExchangeGivesUpAndNamesTheSilentPeer` and
`BootstrapDeadline.DiscoveryWithoutADeadlineStillWaitsForever` pin this.

The cadence is a floor, not a schedule. It is tuned to cost a fraction of a
second on a loss without re-sending into a busy cluster's own congestion. The
tick is only *checked* when the receive wakes up, so the worst case between
two re-sends is just under **2 ×** `BOOTSTRAP_RETRANSMIT`, about 300 ms. A
datagram arriving a moment before the tick instant defers the check to the
next wakeup, which on a quiet socket is one full timeout later. A lost
datagram therefore costs at most about 300 ms, not the run.

The receive uses `MSG_TRUNC`, so a reply longer than the peer's expected size
is dropped, not truncated and accepted as its prefix
(`BootstrapRound.AnOversizedReplyIsDroppedAndTheDeadlineNamesThePeer`). A
signal that interrupts the receive (`EINTR`) is waited through like the
timeout (`BootstrapRound.ASignalInterruptingTheReceiveDoesNotEndTheRound`).

The retransmission tests are `BootstrapRetransmit.DiscoverySurvivesADroppedHello`,
`BootstrapRetransmit.ExchangeSurvivesADroppedInitial`,
`BootstrapRetransmit.ExchangeRetransmitsWhileTheSocketIsBusy` and
`BootstrapRetransmit.ExchangeAnswersALateDiscoveryHello`. The confirmation
tests are `BootstrapRound.AHeardPeerThatHasNotConfirmedIsAskedAgainAndAnsweredBeforeTheRoundLeaves`,
`BootstrapRound.TheRoundLeavesAfterTheLingerTicksWhenAHeardPeerNeverConfirms`,
`BootstrapRound.AConfirmedRoundLeavesAtOnce` and
`BootstrapRound.ADoneRoundAnswersTheHelloThatArrivesWithTheReplyBeforeItLeaves`.

Senders are resolved by the **(source IP, source port)** tuple against the
peer list. A datagram from a tuple the round does not know is dropped as
foreign, whatever its framing. The record checks above (the advertised port
and IP against the source) complete that guard.

After discovery, the RDMA backend runs a second handshake through
[`discovery::exchange`](../internals/cluster.md#discovery-protocol): the same
round, the other configuration. It runs on the **same identity port**
(discovery has closed its socket by then) and addresses each peer at its own
advertised port. The two phases are told apart by the `OobHeader`'s phase
byte, not by a second well-known port. A fixed exchange port would be one port
per *host*, and two co-hosted processes exchanging at the same time would
collide on the bind. The exchange retransmits on the same terms as discovery
([Retransmission](#retransmission)); sharing the port with the phase before
it is precisely why it has to.

!!! warning "`discovery::exchange` needs the identity port free"
    It binds `Options::port` for the duration of the round. That holds during
    init on the RDMA path, whose backend owns no UDP socket, but not under the
    UDP backend, which holds the port for the instance's lifetime. Calling
    `discovery::exchange` there throws `EnvironmentError` (`socket-setup`,
    "Failed to bind socket").

!!! warning "Blocking"
    Discovery is blocking. There is no point continuing if peers are not
    reachable: without discovery, the backend cannot be chosen. It blocks
    *indefinitely* unless `Options::bootstrap_timeout` says otherwise, in
    which case it throws instead of returning a partial cluster.

### Backend selection

After discovery, `init` calls `choose_backend`, which asks the backend
registry (`backends::Registry::builtin()`, see
[Backends → The backend kind and the registry](backends.md#the-backend-kind-and-the-registry)):

1. The registry's order is the priority order: `RDMA`, `AFXDP`, `UDP`, then the kinds the program registered before its first `init`.
2. A backend is *usable* when the local system *and* every remote's record pass its entry's `supported` probe, and its `addressable` rule accepts the cluster. `AFXDP`'s rule is one process per queue set: two records of one host are addressable only when both carry steered, disjoint queue sets (see [Backends → AF_XDP](../internals/backends.md#af_xdp)). The port is not a limit. Every node evaluates the rule over the same cluster view, so the answer is the same everywhere.
3. The first usable backend wins; the registry's factory constructs it. The choice is logged at INFO.

`Commpass::Options::backend` overrides the order and asks for one kind. A kind
the cluster cannot use is refused: `ConfigError` (`backend-unavailable`), the
message naming the registered backends. For AF_XDP the reason is said at
WARNING beside it (`MultiProcIdentity.AfXdpColocationIsDecidedFromTheRecords`).
A kind nothing is registered for is `ConfigError` (`unknown-backend`). The
choice is taken locally after discovery, on records every node holds alike,
so every node reaches the same answer. Nothing confirms it on the wire. See
[Backends](backends.md).

## Register

Between `init` and `run`, register actions on the returned instance. Order
does not matter, with one exception called out below. Every routine is fanned
out from the same frame stream, and every timer runs on the loop thread
beside them.

```cpp
auto instance = Commpass::init("eth0", peers);

instance.receive<Payload>(cond, update);                      // user space
instance.ack<Payload>(cond, update);                          // user space
instance.quorum<Payload>(N, cond, update);                    // user space
instance.receive_kernel<Pkt>(condition, updates);             // XDP
instance.ack_kernel<Pkt>(condition, updates);                 // XDP
instance.quorum_kernel<Pkt>(N, condition, updates);           // XDP
instance.timeout_kernel<Pkt>(1s, condition, expiry_updates);  // XDP
auto tick = instance.cron(100ms, async::Policy::BALANCED, fn);
auto trig = instance.timeout(1s, async::Policy::LOW_POWER, fn);

auto state = instance.create_state<SharedState>();                // optional
auto reg   = instance.create_register<std::uint64_t>("epoch");    // optional
```

See [Communication primitives and routines](communication.md),
[Kernel-side routines](kernel-actions.md), [Timers](timers.md),
[Shared state](state.md) and [Registers](registers.md) for each.

!!! warning "One-sided registers are the one registration whose order matters"
    The register id on the wire is the hash of the register's name, so
    message-plane registers pair by name whatever the creation order. A
    replica holding another register under the id fails the batch with
    `ConfigError` (`register-mismatch`).
    The one-sided plane's **word index** is the exception: it is consumed in
    creation order, so every node must create its one-sided registers in the
    same order. See [Registers](registers.md).

!!! tip "Where does shared state go in this sequence?"
    Call `create_state<T>` *before* registering a kernel-side routine that
    reads the state. That registration creates the state's map and binds the
    routine to it, so a routine naming a state that does not exist is refused:
    `LogicError` (`bad-argument`). For user-space-only programs the order does
    not matter.

## Run

```cpp
void run();
void stop() noexcept;
```

`run()` is the prologue and the loop. The prologue runs once per instance,
whole or not at all. It constructs the `Placement` from the configuration in
force, `Options::system` or the last `config_options()`, and applies it. With
an `isolation_level` other than `NONE` the instance's cores go to the commpass
cgroup and the loop's thread is pinned to the first. The placement is the
instance's, and a second instance of the process asking for isolation is
refused here: `ConfigError` (`isolation-in-use`). Then the configured queue's
interrupt is placed, the power state is held under `HIGH_THROUGHPUT`, and the
loop's wait floor is set. A prologue that throws undoes what it applied and
leaves the instance reconfigurable
(`Configuration.AFailedPrologueLeavesTheInstanceReconfigurable`). Then the
loop runs (`runtime::Loop::run`), which returns once `stop()` has been
observed. A later `run()` returns at once and places nothing twice. The
backend's counters are logged however `run()` leaves, by a return or a throw
(`CommpassRun.TheCountersAreLoggedWhenRunThrowsToo`). The instance runs on
**one thread**, the one inside `run()`: every routine, timer body and posted
task runs on it, in turn. In outline (the body is in `src/commpass.cpp`):

```cpp
void Commpass::run() {
  if (!m_impl->ran) {   // the prologue, once, whole or not at all
    try {
      m_impl->placement.emplace(configuration, system::Topology::read("/sys", nic.name()));
      m_impl->placement->apply();                            // the cores, the away cgroups, this thread pinned
      system::place_interrupts(plan, nic.name(), nic.driver(), m_impl->irq_holds);
      if (configuration.power_level == async::Policy::HIGH_THROUGHPUT) {
        m_impl->power_hold.emplace(m_impl->placement->cores());   // the latency request, the governors
      }
    } catch (...) {
      m_impl->power_hold.reset();
      m_impl->irq_holds.clear();
      m_impl->placement.reset();                             // the destructors restore what was applied
      throw;
    }
    m_impl->ran = true;
    m_impl->loop.set_power_level(configuration.power_level);  // the wait floor
  }
  /* the backend's counters are logged when run() leaves, by a return or a throw */
  m_impl->loop.run();   // while (!stopped) iterate(); then the tasks posted before the stop
}
```

One iteration of the loop (`runtime::Loop::step`, also public as
`Commpass::step(timeout)` for a program that drives the loop itself):

1. The tasks posted with `post()` since the last iteration, oldest first.
2. The timers whose deadline has passed, in deadline order. A cron re-arms itself at `deadline + period`, rebased to now when late. A timeout stays disarmed until its handle re-arms it.
3. Up to eight frames from the backend (`Loop::MAX_POLL`), each dispatched through the routine table before the next. The poll is skipped when the last one emptied the backend and this iteration would block anyway; the readiness descriptor then says when to poll again.
4. When none of that did anything, a wait until the nearest deadline, the caller's timeout or an event, by the loop's [wait mode](timers.md#wait-mode). A `HIGH_THROUGHPUT` timer, a `HIGH_THROUGHPUT` power level, or the RDMA backend under an `AUTO` power level makes it spin. A `BALANCED` idle policy, UDP's own or the `BALANCED` power level, polls for the grace and then blocks. Otherwise it blocks in `ppoll(2)` over its wake descriptor and the backend's readiness descriptor.

!!! note "Action chains are synchronous"
    The full action chain for one frame runs to completion before the loop
    takes the next frame, and the timer bodies run between frames on the
    same thread. The only concurrent writers against your state are
    kernel-side routines running in the kernel, and your own threads.

Kernel-side routines are not in this loop. They run in the kernel and only
surface a packet to user space if their `ReceiveAction` lets it through (see
[Kernel-side routines](kernel-actions.md#receive-action)).

### Stopping

`stop()` asks `run()` to return. It sets a sticky flag and writes the loop's
wake descriptor. A loop blocked in its wait returns at once, and a spinning
one sees the flag on its next check. It is safe from any thread, from a
routine's update, from a timer body and from a signal handler. It is
idempotent and a no-op on a moved-from instance
(`RunStop.StopOnAMovedFromInstanceIsANoOp`). A `stop()` issued before `run()`
makes `run()` return at once, after its prologue
(`RunStop.StopBeforeRunReturnsAtOnce`). `run()` returns after the tasks posted
before the stop; a task posted after it is dropped and counted
(`Loop::dropped_posts`). An exception out of the loop, from the backend or from
a callback, leaves the loop stopped, so a later `run()` returns at once
instead of polling a dead backend. The tests
`RunStop.CronStopsASingleNodeRun`, `RunStop.ReceiveCallbackStopsABackendRun`
and `RunStop.StopFromAnotherThreadWakesABlockedUdpRun` pin the three callers.

Returning from `run()` is the orderly way out. The `Commpass` destructor then
destroys the registers' engine, the loop, the states, the backend, this
instance's share of the XDP dispatcher and the cluster. The XDP program itself
goes with the last share. Then it releases the power state and the interrupts it moved,
and the placement restores the cgroups and the thread's affinity (see
[Concurrency → Shutdown](../internals/concurrency.md#shutdown)). `stop()` itself
drains no in-flight send and tells no peer: it sets the flag and wakes the
loop.

Process exit without `stop()` (`SIGINT`, `SIGTERM`, `exit`) still works, but
abrupt termination skips the destructors; see
[Internals → CPU & isolation → Caveats](../internals/isolation.md#caveats).

!!! note "Single-node `run()`"
    `Commpass::init` only constructs a backend when `remote_nodes` is
    non-empty: peer discovery has to succeed first. On a single-node setup
    like `Commpass::init("lo")` there is no backend, so the loop runs its
    timers and waits on its wake descriptor between them. `backend()` throws
    `ConfigError` (`plane-unsupported`, "Backend not initialized") there. The
    single-node examples (`cron`, `timeout`, `cpu`) call `stop()` from their
    last event and exit; `policies` runs a `runtime::Loop` of its own.

## Accessors

The `Commpass` object also exposes pass-through accessors, useful for sending
packets directly without going through a routine:

| Method                         | Returns                                      |
|--------------------------------|----------------------------------------------|
| `local_system()`               | `system::LocalSystem &`: this node, its interface, its port, its role. Stable for the instance's life. |
| `cluster()`                    | `system::Cluster &`: this node and the discovered peers by position (`Cluster::remote(position)`, `Cluster::find_remote`, `Cluster::discovered_position(ip, port)`). |
| `cluster_size()`               | The nodes of the cluster, self included, whatever their role. |
| `backend()`                    | `backends::Backend &`: `send`, `broadcast`, `multicast`. Throws `ConfigError` (`plane-unsupported`) on a single node. |
| `backend_kind()`               | The chosen `backends::Kind`. |
| `routines()`                   | `RoutineTable &`: the user-space routines and the keyed quorum's counters. |
| `remote_memory()`, `one_sided()` | The backend's passive slots and its one-sided plane. Each throws `ConfigError` (`plane-unsupported`) when the backend has none. |
| `one_sided_supported()`, `one_sided_words_left()` | Whether one-sided registers can be created here, and how many more. |
| `xdp_dispatcher()`             | The interface's one XDP program, probed and attached on the first call. |
| `is_kernel_action_supported()` | `false` for RDMA, for a process that cannot load XDP programs, or for an interface that takes none. It probes the interface on the first call that reaches it. On a busy interface it throws `EnvironmentError` (`xdp-attach`). |
| `system_configuration()`       | The `system::SystemConfiguration` in force. |
| `step(timeout)`, `post(task)`  | One iteration of the loop, and a task for its next iteration (see [Run](#run)). |

`backend().send(remote, payload)` is the one most examples use to push a
packet outside of a routine. See
[`examples/receive.cpp`](https://github.com/swystems/commpass/blob/main/examples/receive.cpp),
which sends to `cluster().position(name)`.
