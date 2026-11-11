# System configuration

!!! info "Source of truth"
    [`include/commpass/options.h`](https://github.com/swystems/commpass/blob/main/include/commpass/options.h)
    (`Commpass::Options`, every field with its default and its comment).
    [`include/system/configuration.h`](https://github.com/swystems/commpass/blob/main/include/system/configuration.h)
    (`system::SystemConfiguration`) and
    [`include/system/cpu/isolation.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/isolation.h)
    (the two enums).
    [`include/system/cpu/placement.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/placement.h)
    and [`include/system/cpu/power.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/power.h)
    (what `run()` applies). [`include/utils/policy.h`](https://github.com/swystems/commpass/blob/main/include/utils/policy.h)
    (the wait policies). [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)
    (`init`, `config_options`, the `run()` prologue). The signatures are in [API → `init`](../api.md#init).

What a program sets about the host and the instance, before `run()`. In the
code that is `Commpass::Options`, given to [`init`](lifecycle.md). Its `system`
field is the system configuration, one struct (`system::SystemConfiguration`):
the isolation level, the kernel-isolated cores, the power level, the cores and
the queues. `Commpass::config_options()` sets it again between `init` and
`run()`, whose prologue applies it.

## What a program sets

| field | what it decides | default |
|---|---|---|
| `backend` | The [backend](backends.md): `Kind::UDP`, `Kind::AFXDP`, `Kind::RDMA`, or a kind the program registered before its first `init` (`Kind("IO_URING")`). Unset, the registry picks the first kind every node supports, in its order. | `std::nullopt` |
| `log_level` | The logger's level, applied before the interface is described. | `Logger::DEFAULT_LEVEL`, WARNING |
| `system` | The system configuration, `system::SystemConfiguration`: the five fields of the [next table](#the-system-configuration). Read at `init`, where `queues` is fixed. In force until `config_options()` replaces the rest before `run()`. | `{}` |
| `role` | `MEMBER`: a replica, which hosts a slot of every register, serves, and counts in quorums. `CLIENT`: issues operations, hosts nothing, never serves, never counts. Recorded on the local system at `init` and carried by the discovery record. | `MEMBER` |
| `port` | The UDP port of this process. Discovery, the RDMA bring-up and the UDP data plane share it. Several processes on one host take different ports. `0` is refused: `ConfigError` (`invalid-option`). | `constants::DEFAULT_PORT`, 13254 |
| `udp_socket_buffer` | The UDP data socket's kernel receive and send buffers, in bytes. The privileged `SO_RCVBUFFORCE` and `SO_SNDBUFFORCE` are preferred; without the privilege the sysctl-capped variants. A clamped request is a WARNING naming the sysctl. `0` leaves the kernel defaults. Only the UDP backend reads it. | 16 MB |
| `afxdp_umem_frames` | The frames of the AF_XDP UMEM, one page each. Half stay posted on the fill ring. A power of two, at least 4096. Only the AF_XDP backend reads it. | 4096 |
| `arena` | The arena's geometry, `mem::ArenaGeometry`: the slot's bytes and the receive, send and landing pools every backend builds from. UDP and AF_XDP refuse a slot above the interface's MTU: `ConfigError` (`slot-exceeds-mtu`). RDMA carries the four numbers in its record and refuses a peer whose geometry differs: `ConfigError` (`peer-record`). | 1500 / 4096 / 2048 / 16 |
| `rdma_multicast` | The RDMA hardware multicast group: `AUTO`, attached when the port is an active Ethernet or RoCE port, else the unicast loop; or `OFF`, always the unicast loop. | `AUTO` |
| `udp_multicast_group` | The IP multicast group the UDP backend joins and `multicast` sends to. Unset, `multicast` is one datagram to the limited broadcast address. When any peer's port differs from this process's, `multicast` and `broadcast` take the unicast loop whatever this says, decided once at construction and logged at INFO. Outside 224.0.0.0/4 it is refused at `init`: `ConfigError` (`udp-multicast-group`). | `std::nullopt` |
| `balanced_grace` | How long a `BALANCED` loop keeps polling after an event before it blocks. Zero blocks at once. | 200 µs, `runtime::Loop::DEFAULT_GRACE` |
| `bootstrap_timeout` | A budget per bootstrap round, or none: forever. On expiry the round throws `EnvironmentError` (`peer-unreachable`) naming the peers still missing. See [Lifecycle → Retransmission](lifecycle.md#retransmission). | `std::nullopt` |

The API page lists every field with its type and default under
[API → `Options`](../api.md#options), and the throws of `init` under
[API → `init`](../api.md#init). The isolation and the placement are
[Internals → CPU & isolation](../internals/isolation.md). The backends' own
knobs are [Internals → Backend implementations](../internals/backends.md).

### The system configuration

`system::SystemConfiguration` has five fields. `Options::system` holds them
for `init`; `config_options()` may replace all but `queues` before `run()`.

| field | what it decides | default |
|---|---|---|
| `isolation_level` | `NONE`: the cores untouched, the loop's thread wherever the kernel schedules it. `BALANCED`: the instance's cores go to the commpass cgroup, and `user.slice` is moved off them. `HIGH_PERFORMANCE`: as `BALANCED`, and every sibling cgroup of the root with a cpuset is moved off the cores and the SMT siblings kept free. The data NIC's interrupts are moved off them too, except the configured queue's. A host keeps three cores for the rest, so fewer than four is refused: `EnvironmentError` (`too-few-cores`). | `NONE` |
| `kernel_isolated_cores` | What the automatic choice does with the cores the operator reserved at boot (`isolcpus=`). `IGNORE`: never takes one, and an explicit set naming one is refused. `PREFER`: takes one first, one on the data NIC's node before the others, and falls back to the choice by topology when the boot line has none. `REQUIRE`: like `PREFER`, refused at `run()` when no boot-isolated core exists: `EnvironmentError` (`isolation`). | `IGNORE` |
| `power_level` | The floor under an idle loop's wait on every backend, an `async::Policy`. `AUTO` sets none and leaves each backend its own wait: RDMA spins, UDP polls for the grace then blocks, AF_XDP blocks. `HIGH_THROUGHPUT` makes every loop spin, and holds the cores' power state from `run()` to the instance's end. `BALANCED` gives a loop that would block at once the grace first. `LOW_POWER` raises nothing, and lowers the wait on RDMA alone. See [The policies](#the-policies). | `AUTO` |
| `cores` | The instance's cores. An explicit set is checked against the host before any cgroup is touched: not empty, no core twice, every core online, none boot-isolated under `IGNORE`. A refused set is `ConfigError` (`isolation`) naming the core. Empty: one core chosen by topology. Core 0 is skipped, the boot-isolated cores come first under `PREFER` and `REQUIRE`, then the data NIC's NUMA node. The loop's thread is pinned to the first core; the commpass cgroup gets the set. | `{}` |
| `queues` | The NIC RX queues asked for. Each is checked against the NIC's RX queue count at `init`: `ConfigError` (`queues`) for one the NIC lacks. The list is the request AF_XDP resolves into its queue set. Empty: queue 0 steered on a NIC that steers, every RX queue on one that does not. One queue on a NIC that steers: that queue steered. Several queues with steering, or a proper subset without, are refused: `ConfigError` (`queues`). The first entry is the UDP steering rule's queue and the RDMA receive completion vector. With exactly one entry its interrupt is placed while the instance runs; with several the host's placement is kept. Fixed at `init`. | `{}` |

The tests `Configuration.OptionsSystemIsTheConfigurationInForceUntilConfigOptions`,
`Configuration.ConfigOptionsAfterRunIsRefusedByCode`,
`Configuration.SeveralQueuesAreCheckedAgainstTheNicNotCounted` and
`Configuration.QueuesAfterInitAreRefusedByCode` pin the struct's rules. The
core choice is pinned by `Topology.TheAutomaticChoiceSkipsCoreZeroAndSiblingsAndPrefersTheNicsNode`,
`Topology.BootIsolatedCoresComeFirstUnderPrefer`,
`Topology.RequireWithoutBootIsolatedCoresIsRefusedByCode` and
`Topology.AnImpossibleCoreSetIsRefusedByCodeBeforeTheCgroup`.

## The policies

A timer's `Policy` is `HIGH_THROUGHPUT`, `BALANCED`, `LOW_POWER` or `AUTO`: the
knob that trades CPU cycles for timing precision, given per `cron` and
`timeout` ([Timers → Policy](timers.md#policy)). `AUTO` resolves by the
interval: below 100 µs `HIGH_THROUGHPUT`, below 10 ms `BALANCED`, else
`LOW_POWER` (`async::choose_policy`).

An idle loop waits by two policies: its idle policy and the policy of the
most demanding armed timer
([Timers → The loop's wait mode](timers.md#wait-mode)). The idle policy is the
backend's own, raised to `power_level` when the backend's is less demanding.
As an idle policy, `HIGH_THROUGHPUT` is a spin, `BALANCED` a spin for the grace
and then a block, `LOW_POWER` a block. So `power_level` is the same vocabulary
at the instance's level:

- `AUTO` sets no floor and leaves each backend its own wait. That is a spin
  on RDMA, the grace and then a block on UDP, and a block on AF_XDP.
- `HIGH_THROUGHPUT` makes every loop spin. It also holds the cores' power state
  from `run()` to the instance's end (`system::PowerHold`). That is the PM QoS
  latency request at 0 through `/dev/cpu_dma_latency`, and `performance`
  written to the cores' `scaling_governor`. The cores are the placement's,
  so under `NONE` no governor is written. A host without cpufreq skips the
  governor silently. A file the host refuses (no root) is skipped, every
  refusal in one WARNING, and nothing is thrown
  (`Power.WithoutRootTheHoldIsSkippedWithOneWarning`).
- `BALANCED` gives a loop whose backend blocks at once, AF_XDP's, the grace
  spin before the block. A UDP loop has the grace already.
- `LOW_POWER` is the least demanding policy, so as a floor it raises nothing:
  a UDP loop keeps its grace.

A floor cannot lower a backend's own wait, and RDMA is the one backend the
level can lower. Its backend takes the level `init` was given as its own idle
policy, and `HIGH_THROUGHPUT` when that level is `AUTO`. So `BALANCED` in
`Options::system` makes an RDMA loop poll for the grace and then block, and
`LOW_POWER` makes it block at once. A level set later through
`config_options()` reaches the loop's floor only.

The floor is set in `run()`'s prologue, so a program that only calls `step()`
waits by the backend's own policy. `Loop.ThePowerLevelFloorsTheWaitMode` and
`Loop.AnIdleStepWaitsByThePowerLevel` pin the floor.

## What `run()` applies

`run()`'s prologue applies the configuration in force: `Options::system`, or
the last `config_options()`. `config_options()` is accepted after `init` and
before `run()`. After `run()` it throws `LogicError` (`config-after-run`). A `queues` other than the one `init` had is refused:
`ConfigError` (`queues`), because the backend bound its queue at `init`.

With an isolation level other than `NONE` the `Placement` is constructed in
the prologue. It takes the process's one isolation hold. A second instance
asking for it throws `ConfigError` (`isolation-in-use`) at its `run()`,
while `Placement::isolation_held()` returns true
(`Placement.TwoInstancesTheSecondAskingForIsolationIsRefusedByCode`). It owns
the `commpass` cgroup, gives it the cores, and pins the loop's thread to the
first. The kernel-isolated cores are adopted or required per
`kernel_isolated_cores`. Then the configured queue's interrupt is placed, and
under `HIGH_PERFORMANCE` the data NIC's other vectors are moved off the cores.
Under `HIGH_THROUGHPUT` the power state is held. The loop takes `power_level`
as its wait floor. A prologue that throws undoes what it applied, and the
instance stays reconfigurable: `config_options()` again, then `run()`
(`Configuration.AFailedPrologueLeavesTheInstanceReconfigurable`). The details,
the cgroup v1 and v2 paths and the caveats are
[Internals → CPU & isolation](../internals/isolation.md).
