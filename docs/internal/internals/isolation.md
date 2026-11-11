# CPU & isolation

!!! info "Source of truth"
    The placement: [`include/system/cpu/placement.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/placement.h)
    (`Placement`: the instance's member, the hold, `apply()`) and
    [`src/system/cpu/placement.cpp`](https://github.com/swystems/commpass/blob/main/src/system/cpu/placement.cpp).
    The CPU model and the cgroups: [`include/system/cpu/cpu.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/cpu.h),
    [`src/system/cpu/cpu.cpp`](https://github.com/swystems/commpass/blob/main/src/system/cpu/cpu.cpp),
    [`include/system/cpu/cgroup.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/cgroup.h),
    [`src/system/cpu/cgroup.cpp`](https://github.com/swystems/commpass/blob/main/src/system/cpu/cgroup.cpp).
    The options and the host: [`include/system/cpu/isolation.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/isolation.h),
    [`include/system/configuration.h`](https://github.com/swystems/commpass/blob/main/include/system/configuration.h),
    [`include/commpass/options.h`](https://github.com/swystems/commpass/blob/main/include/commpass/options.h),
    [`include/system/cpu/topology.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/topology.h),
    [`src/system/cpu/topology.cpp`](https://github.com/swystems/commpass/blob/main/src/system/cpu/topology.cpp).
    The power state and the interrupts: [`include/system/cpu/power.h`](https://github.com/swystems/commpass/blob/main/include/system/cpu/power.h),
    [`src/system/cpu/power.cpp`](https://github.com/swystems/commpass/blob/main/src/system/cpu/power.cpp),
    [`include/system/nic/queue_interrupt.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/queue_interrupt.h),
    [`src/system/nic/queue_interrupt.cpp`](https://github.com/swystems/commpass/blob/main/src/system/nic/queue_interrupt.cpp).
    The thread functions and the core lists: [`include/runtime/async/thread.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/thread.h)
    (`this_thread::assign_cores`, `get_cores`),
    [`include/utils/intervals.h`](https://github.com/swystems/commpass/blob/main/include/utils/intervals.h).
    The `run()` prologue: [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp).

CPU isolation gives the loop's thread a core of its own (or an explicit set) and
moves other processes onto the remaining cores. The goal is less scheduling
jitter on the one thread commpass cares about: the instance has one thread, the
loop's. It runs the receive side, every `cron` and `timeout`, and the posted
work.

## IsolationLevel

```cpp
enum class commpass::system::IsolationLevel {
  NONE,             // no isolation: the loop's thread runs wherever the kernel schedules it
  BALANCED,         // the instance's cores go to the commpass cgroup; user.slice is moved off them
  HIGH_PERFORMANCE  // as BALANCED, plus every sibling cgroup of the root and the data NIC's other interrupts moved off them
};

static constexpr IsolationLevel DEFAULT_ISOLATION_LEVEL = IsolationLevel::NONE;
```

Selected through [`SystemConfiguration::isolation_level`](../api.md#init):
`Options::system` at `init`, or `config_options()` between `init` and `run()`.
The configuration in force when `run()` starts is the one applied.

| Level              | What happens                                                              | Use when                                                                 |
|--------------------|---------------------------------------------------------------------------|--------------------------------------------------------------------------|
| `NONE`             | Nothing. The loop's thread runs wherever the kernel schedules it.         | Local development and single-node tests. |
| `BALANCED`         | The instance's cores (the configuration's, or one chosen by topology) go to the commpass cgroup. `user.slice` is moved off them. The loop's thread is pinned to the first. | A deployment that wants the loop shielded from the users' processes. |
| `HIGH_PERFORMANCE` | As `BALANCED`. Every sibling cgroup of the root with a cpuset is moved off the cores and off the SMT siblings the automatic choice keeps free. Those are `user.slice`, `system.slice`, `init.scope` and, when present, `machine.slice`. The data NIC's other interrupts are moved off the cores too (below). On a host with fewer than four cores it throws `EnvironmentError` (`too-few-cores`): three must remain for everything else. | A measurement that wants the core to itself. The detector probes' `FD_ISOLATION=high`. |

### What no level can move

No level moves the per-CPU kernel threads or the scheduler tick. Only the
kernel's boot line does (`isolcpus=`, `nohz_full=`, `rcu_nocbs=`). The boot
shield play (`ansible/commpass/shield.yaml`, `just shield <preset> <cores>|stock`)
writes them for a core range through grub and reboots when the boot line
changed. It then moves the workqueues off those cores and lifts the RT runtime
cap. Those two settings do not survive a reboot: run the play again after one.
The capabilities probe reports `/sys/devices/system/cpu/isolated` as the matrix
header's `isolated cores`. `kernel_isolated_cores` `PREFER` or `REQUIRE`
chooses those cores first ([below](#kernel-isolated-cores)).

### The queue's interrupt

When the configuration names one queue (`SystemConfiguration::queues`) and the
level is not `NONE`, the `run()` prologue places that queue's interrupt as well.
The vector is found among the device's vectors by the naming its driver gives
them (`system::queue_irq`, [NIC → The queue's interrupt](nic.md#queue-interrupt)).
It goes to the loop's core, so the wake-up is local. When the power level is
`HIGH_THROUGHPUT` and the set has two cores or more, it goes to the set's last
core: the loop spins on the first. When the loop spins on its only core, the
interrupt stays where the host has it. A spinner needs no wake-up, and the
vector's handler and softirq on that core would preempt it. The affinity in
force before is written back when the instance dies (`system::IrqAffinity`).

Under `HIGH_PERFORMANCE` every other vector of the data NIC is moved off the
instance's cores and the siblings kept free; a refused move ends that pass with
a WARNING. A device without vectors (a virtual NIC) or a queue without a vector
of its own (virtio's shared one) is a WARNING. So is a vector the kernel
refuses to move: never a failure of `run()`.

## What `Commpass::init()` and `run()` do

`init` stores `Options::system` as the configuration in force and fixes
`queues` there. `config_options()` replaces the rest until `run()`, which
applies it once, in its prologue. The isolation is the instance's:
`system::Placement`, a member of the instance, so constructing an instance
mutates nothing on the host.

When `isolation_level != NONE`, the prologue reads the host and constructs the
`Placement` from it. The host is `system::Topology::read`: sysfs as the kernel
writes it. It holds the online CPUs, their SMT siblings and NUMA nodes, the
data NIC's node and the boot-isolated cores. It throws `EnvironmentError`
(`isolation`) when the CPUs cannot be read; a test gives a made-up tree. The
constructor:

1. Refuses `HIGH_PERFORMANCE` on a host with fewer than four cores
   (`EnvironmentError`, `too-few-cores`), before anything is held.
2. Checks an explicit `SystemConfiguration::cores` against the host before any
   cgroup is touched (`check_cores`): not empty, no core twice, every core
   online, none boot-isolated under `IGNORE`. A refused set is a `ConfigError`
   (`isolation`) naming the core.
3. Takes the process's **one isolation hold**. A second instance of the process
   asking for isolation throws `ConfigError` (`isolation-in-use`) at its
   `run()`. One cgroup per process is the kernel's model; the other
   instances run with `NONE` beside the holder.
4. Saves the calling thread's affinity. Attaching the process to the commpass
   cgroup resets every thread's mask to the cgroup's effective set, so the save
   comes first.
5. Constructs the CPU model: creates the `commpass` cgroup (no cores yet),
   attaches the process to it and opens the level's away cgroups. A refusal
   here (`EnvironmentError`, `cgroup-write`: no root, no cgroup v2) releases
   the hold before it propagates.

Then `Placement::apply()` (with `NONE` it returns at once after a debug line):

1. Settles the cores. An explicit set is the set. An empty one is the choice by
   topology (`choose_cores`), which takes one core. Core 0 is skipped: the
   boot-time timers and the unpinned interrupts land there. The offline CPUs
   are skipped. The boot-isolated cores come first under `PREFER` and
   `REQUIRE`. The data NIC's NUMA node (`/sys/class/net/<if>/device/numa_node`)
   is preferred. Under `HIGH_PERFORMANCE` that core's SMT siblings
   (`topology/thread_siblings_list`) are kept free of every other cgroup. The
   set and its rule are logged at INFO. The automatic choice takes one core;
   an explicit list is the operator's.
2. Gives the commpass cgroup the set (`CPU::isolate(cores, kept_free)`) and
   moves the away cgroups off the set and the siblings kept free.
3. Pins the calling thread to the set's first core (`CPU::pin_this_thread`).
   `dedicated_core()` names it, `dedicated_cores()` is the set's size,
   `cores()` the set, `kept_free()` the siblings. A second `apply()` re-pins
   to the same core and touches no cgroup.

Then the prologue places the interrupts ([above](#the-queues-interrupt)) and,
under `HIGH_THROUGHPUT`, takes the power state ([below](#power-level)). A
prologue that throws undoes what it applied before the exception leaves
`run()`: the power hold, the interrupts and the placement are reset. Nothing
stays held, and the instance stays reconfigurable (`config_options()` again,
then `run()`). A later `run()` on an instance that ran (after `stop()`)
places nothing twice and returns at once.

Then the loop runs on that thread: every timer and routine with it. The
placement is destroyed after everything else of the instance; the interrupts
and the power state are restored before it. Its destructor restores the
cgroups first, through the CPU model. The commpass cgroup narrowed the thread's
mask to the set, so the wider mask takes only once that cgroup is gone. Then it
restores the thread's affinity, on the thread that constructed it. The hold
goes last, so a later instance of the process may take it.

When `isolation_level == NONE`, none of the above runs and the thread stays
on whatever core the kernel picks.

## The power level {#power-level}

`SystemConfiguration::power_level` is an `async::Policy`: the floor under an
idle loop's wait, on every backend
([Timers → The loop's wait mode](../programming-model/timers.md#wait-mode)).
The `run()` prologue hands it to the loop (`Loop::set_power_level`). The loop
keeps one idle policy, the backend's own raised to the level, and an idle
iteration waits by it (`Loop::refresh_idle_policy`, `Loop::wait`):

| Level | UDP (own policy `BALANCED`) | AF_XDP (own policy `LOW_POWER`) | RDMA (own policy: the level `init` had) |
|---|---|---|---|
| `AUTO` | the grace, then a block | a block | a spin |
| `HIGH_THROUGHPUT` | a spin | a spin | a spin |
| `BALANCED` | the grace, then a block | the grace, then a block | the grace, then a block |
| `LOW_POWER` | the grace, then a block | a block | a block |

`AUTO` sets no floor. `LOW_POWER` is the least demanding policy, so as a floor
it raises nothing and cannot lower a backend's own wait. It lowers the wait
on RDMA only because that backend takes the level `init` was given as its own
idle policy, with `HIGH_THROUGHPUT` for `AUTO`. A level that `config_options()`
sets after `init` reaches the loop's floor and not the RDMA backend. An armed
timer's policy can still ask for more than the idle policy does. A program
that only calls `step()` never runs the prologue, so its loop has no floor.

Under `HIGH_THROUGHPUT` the instance also holds the cores' power state,
`system::PowerHold` (`include/system/cpu/power.h`), from the `run()` prologue
to the instance's end:

- The kernel's PM QoS latency request. `/dev/cpu_dma_latency` is opened, `0`
  is written, and the file is kept open. No core enters a deep sleep state
  while the request lives; the kernel drops it when the file closes. A host
  without the file gets a debug line and no request.
- `performance` written to the `scaling_governor` of the instance's cores (the
  placement's set; none under `NONE`). Each core's value before is written
  back at destruction. A host without cpufreq (the VM) skips the governor
  silently.

Nothing is thrown. A file the host refuses (no root) is skipped, and every
refusal goes in one WARNING; the loop's wait floor holds either way. The unit
test does this on made-up `/sys` and `/dev` trees. The privileged test reads
the kernel's aggregate limit back (`0` while held) and the governor's value
before afterwards. It also checks the instance holds the request until it is
destroyed, not until `run()` returns.

## The thread functions {#thread-functions}

[`include/runtime/async/thread.h`](https://github.com/swystems/commpass/blob/main/include/runtime/async/thread.h)
is the namespace `async::this_thread`: three functions over `system::CPU` for
the calling thread, and no thread class.

```cpp
namespace commpass::async::this_thread {
  void assign_cores(const cpu_set_t &cores);                    // pin to `cores`
  void assign_cores(std::initializer_list<std::size_t> cores);  // the same over core numbers
  std::vector<std::size_t> get_cores();                         // the cores this thread may run on
}
```

`assign_cores` throws `EnvironmentError` (`isolation`, "Failed to set thread
affinity") for a core the host does not have or an empty set. It never no-ops. `get_cores` reports a refused query the
same way ("Failed to get thread affinity"). The `run()` prologue pins the
loop's thread through `CPU::pin_this_thread`; a program that places its own
thread by hand calls `assign_cores` directly
([Timers → Recipes](../programming-model/timers.md#recipes)).

## Kernel-isolated (isolcpus) cores {#kernel-isolated-cores}

By default commpass **never touches** the cores the operator reserved at boot
with `isolcpus=` (listed in `/sys/devices/system/cpu/isolated`): they are
assumed dedicated to another workload. `SystemConfiguration::kernel_isolated_cores`
opts out of that rule, so a benchmark can hand commpass the strongest CPU
shield the kernel offers.

```cpp
enum class commpass::system::KernelIsolatedCores {
  IGNORE,   // the default: boot-isolated cores are left untouched
  PREFER,   // the automatic choice takes them first; falls back when none exist
  REQUIRE,  // like PREFER, but refused at run() when the boot line has none
};
```

| Value     | Behaviour                                                                                                                                                                    |
|-----------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `IGNORE`  | The default. Boot-isolated cores are the operator's: the automatic choice never takes one, and an explicit set naming one throws `ConfigError` (`isolation`). |
| `PREFER`  | The automatic choice takes a boot-isolated core **first** (one on the data NIC's node before the others), so the loop's core is a kernel-shielded one. It falls back to the choice by topology when the boot line has none, so the same binary runs unchanged on an untuned machine. An explicit set may name one. |
| `REQUIRE` | Like `PREFER`, but `run()` **throws** when no boot-isolated core exists. For benchmarks and dedicated deployments where a silent fallback to unshielded cores would invalidate the results. |

The choice happens in the `run()` prologue (step 1 of `apply()` above), and
only when `isolation_level != NONE`. The option decides which cores the choice
considers first, so it means nothing without isolation. `REQUIRE` raises
`EnvironmentError` (`isolation`, "kernel_isolated_cores=REQUIRE but no
boot-isolated cores exist …").

!!! tip "Setting it from the failure-detector probes"
    The detector probes read the environment variable
    `FD_KERNEL_CORES=ignore|prefer|require` (`parse_kernel_cores_env()` in
    `examples/protocols/fd_core.h`; `examples/clean/fd_harness.h` has its
    own). The `ansible/commpass/ukharon_fp.yaml` play passes it through as
    `fd_kernel_cores`, so an A/B run compares shielded and unshielded cores
    without recompiling.

## Placement and the CPU model {#placement}

`commpass::system::Placement` is the instance's: constructed in the `run()`
prologue from the configuration in force (`isolation_level`,
`kernel_isolated_cores`, `cores`) and the host's topology, destroyed after
everything else of the instance. With `NONE` it holds nothing: `holds()` is
false, `cpu()` empty, `dedicated_cores()` 0, `dedicated_core()` a `LogicError`
(`bad-argument`), and `apply()` a no-op. Otherwise it holds the process's
isolation (`Placement::isolation_held()` is the process-wide fact, an atomic)
and owns a `commpass::system::CPU`, which at construction:

- Takes the host's CPU range from the topology (one past the highest online
  CPU id), so a hot-unplugged CPU below it stays in the away list's range.
- Initialises libcgroup (`CGroupInitializer`), creates a `commpass` cgroup
  with no cores and attaches the current process to it.
- Opens the level's away cgroups (`CPU::away_cgroups`): `user.slice` under
  `BALANCED`; `user.slice`, `system.slice`, `init.scope` and `machine.slice`
  under `HIGH_PERFORMANCE`. An absent `machine.slice` is a debug line; any
  other absent one is a refusal (`cgroup-write`).

```cpp
class Placement {
 public:
  Placement(const SystemConfiguration &configuration, const Topology &topology);  // the checks, the hold, the cgroup
  ~Placement();                                       // the cgroups and the affinity restored, the hold released
  void apply();                                       // the run() prologue: the cores settled, the cgroup given them, this thread pinned
  IsolationLevel level() const noexcept;
  bool holds() const noexcept;                        // this placement holds the process's isolation
  static bool isolation_held() noexcept;              // any placement of this process does
  std::size_t dedicated_cores() const noexcept;       // 0, or the set's size after apply()
  std::size_t dedicated_core() const;                 // the loop's core after apply(): the set's first; bad-argument before
  const std::vector<unsigned> &cores() const noexcept;
  const std::vector<unsigned> &kept_free() const noexcept;  // the SMT siblings kept free (HIGH_PERFORMANCE's automatic choice)
  const Topology &topology() const noexcept;
  const std::optional<CPU> &cpu() const noexcept;     // nullopt with NONE
  static constexpr unsigned MIN_CORES_HIGH_PERFORMANCE = 4;
};

struct Topology {                                     // system/cpu/topology.h
  unsigned cores;                                     // one past the highest online CPU id
  std::vector<unsigned> online;
  std::vector<std::vector<unsigned>> siblings;
  std::vector<int> numa_node;
  int nic_node;                                       // -1 when absent or unknown
  std::vector<unsigned> boot_isolated;
  static Topology read(const std::filesystem::path &root = "/sys", const std::string &interface = "");
};

struct CoreChoice { std::vector<unsigned> cores; std::vector<unsigned> excluded_siblings; std::string reason; };
CoreChoice choose_cores(const Topology &, IsolationLevel, KernelIsolatedCores);            // the automatic choice and its rule
void check_cores(const Topology &, std::span<const unsigned> cores, KernelIsolatedCores);  // an explicit set against the host
```

The public surface of the CPU model:

```cpp
class CPU {
 public:
  CPU(IsolationLevel level, std::size_t cores);   // the commpass cgroup created and attached, the level's away cgroups opened; cores: the topology's range
  std::size_t cores() const noexcept;
  bool        is_isolated_core(std::size_t core) const noexcept;   // one the instance holds, after isolate()
  void        isolate(std::span<const unsigned> cores, std::span<const unsigned> kept_free);
  const CGroup &commpass_cgroup() const noexcept;
  static std::vector<std::string> away_cgroups(IsolationLevel level);

  // helpers
  static cpu_set_t make_empty_cpuset();
  static cpu_set_t make_cpuset(std::size_t core);
  static cpu_set_t make_cpuset(const std::ranges::range auto &cores);
  static void      pin_this_thread(const cpu_set_t &cores);
  static std::vector<std::size_t> this_thread_cores();
};
```

`isolate(cores, kept_free)` writes the set to the commpass cgroup's
`cpuset.cpus` and rewrites every away cgroup's to the *complement* of the set
and the siblings kept free, so their processes are evicted. A second call with
the same sets changes nothing.

!!! warning "Not thread-safe"
    `CPU` is not thread-safe; its owner's thread drives it (the instance's
    thread, in the `run()` prologue). The one process-wide fact, the hold,
    is an atomic.

## CGroup wrapper

`commpass::system::CGroup` is an RAII wrapper around libcgroup's
`struct cgroup *`. It is always associated with the `cpuset` controller and
remembers the controller's `cpuset.cpus` string at construction. Destruction
writes that string back and, when the object created the cgroup
(`CGroup::create(name)`), deletes it. The private constructor takes libcgroup's
handle, the cgroup's name and an `Origin`, `OPENED` or `CREATED`: the origin
says whether the object deletes the cgroup at destruction.

Every `cpuset.cpus` write (`assign_cores`, `reset_cores`) checks both libcgroup
return codes and then reads `cpuset.cpus.effective` back, so an isolation that
did not happen never looks like one that did. A refused write, or one the
kernel accepted without applying, throws `EnvironmentError` (`cgroup-write`)
naming the cgroup, the request and the reason. The second case is a core
outside the parent's set, or a cpuset controller that is not enabled.
`effective_cpus()` exposes the
read-back. The destructor's restore stays best-effort but logs a WARNING when
it fails or, for an opened cgroup, when the read-back differs.

```cpp
struct CGroupInitializer {                            // libcgroup's one-time cgroup_init, held first by the CPU model
  CGroupInitializer();                                // throws cgroup-write when libcgroup cannot initialise
};

class CGroup {
 public:
  explicit CGroup(const std::string &name);           // open an existing cgroup
  static  CGroup create(const std::string &name);     // create a new one with no cores; deleted by the destructor
  ~CGroup();                                          // the cores it had written back (a WARNING when that fails); a created cgroup deleted

  void attach() const;                                // move the calling process into the cgroup
  void assign_cores(const std::ranges::range auto &cores) const;  // written and verified; throws cgroup-write
  void reset_cores(std::size_t max_cores);                        // every core up to max_cores, the new state to restore
  std::string effective_cpus() const;                             // cpuset.cpus.effective, re-read from the kernel

 private:
  enum class Origin : std::uint8_t { OPENED, CREATED };
  CGroup(struct cgroup *group, Origin origin, std::string name);
};
```

`assign_cores(range)` formats the range with
[`utils::interval_to_string`](#interval-utility) and writes it into
`cpuset.cpus`.

The state to restore is the `cpuset.cpus` string read when the cgroup was
opened. When that string was empty, it is the `cpuset.cpus.effective` read
then. An empty list means the parent's set, the kernel refuses an empty list
on a populated cgroup, and libcgroup writes nothing for one. The destructor
writes it back and reads the effective set again; a mismatch is a WARNING,
never silent. A cgroup the object created keeps its empty list and is deleted
as is.

## Interval utility {#interval-utility}

[`include/utils/intervals.h`](https://github.com/swystems/commpass/blob/main/include/utils/intervals.h)
provides three free functions in the `commpass::utils` namespace. The cgroup
wrapper writes its cpusets with them, the topology reader parses the kernel's
CPU lists (`online`, `isolated`, `thread_siblings_list`, a node's `cpulist`),
and the interrupt affinity writes its list.

| Function                                            | Example                                                                |
|-----------------------------------------------------|-------------------------------------------------------------------------|
| `interval_to_string(range, sort_values = true)`     | `{1,2,3,4,5,7,8}` → `"1-5,7-8"`                                         |
| `string_to_interval(text)`                          | `"1-5,7-8"`     → `{1,2,3,4,5,7,8}` (a `std::vector<int>`)              |
| `invert_interval(range, lowest, highest)`           | `{1,2,5}` over `[0,7]` → `{0,3,4,6,7}`                                  |
| `invert_interval(text,  lowest, highest)`           | `"1-5,8-10,12,15"` over `[0,15]` → `"0,6-7,11,13-14"`                   |

`invert_interval` keeps the previous value in a `std::optional` instead of a
sentinel below `lowest`. With an unsigned `T` a sentinel would wrap, and an
empty interval would invert to nothing instead of the whole range.
`CPU::isolate` uses the `size_t` instantiation for the away list, from 0.
`string_to_interval` throws what `std::stoi` throws on a token that is not a
number.

These are exercised by `tests/unit/utils/intervals_test.cpp`.

## cgroup v1 vs v2

The libcgroup calls the wrapper makes (`cgroup_init`, `cgroup_get_cgroup`,
`cgroup_set_value_string("cpuset.cpus", …)`, `cgroup_modify_cgroup`, …) go to
the hierarchy libcgroup found mounted at `cgroup_init`. Nothing in commpass
probes whether the host is cgroup v1, v2 or hybrid. The privileged tests read
`/sys/fs/cgroup/<name>/cpuset.cpus.effective`, the unified hierarchy's path.
On a host where libcgroup does not find `user.slice`,
`CGroup::CGroup(name)` throws `EnvironmentError` (`cgroup-write`, "Failed to
get cgroup") in the `run()` prologue. The error code's advice: run as root
with cgroup v2 mounted, or isolation `NONE`.

## Caveats

- **Isolation is process-wide**. The CPU model modifies the host's cgroup
  hierarchy, which is why one instance per process may hold it
  (`isolation-in-use` for a second). Other processes in `user.slice` are
  rescheduled to the non-isolated cores. The destructor restores the previous
  `cpuset.cpus` strings and verifies the kernel took them (a WARNING
  otherwise). A list that was empty (the parent's set) is restored as the
  effective set the wrapper read when it opened the cgroup
  ([CGroup wrapper](#cgroup-wrapper)).
- **Abrupt termination skips cleanup**. `kill -9`, a segfault or `std::_Exit`
  bypass the destructors. The cgroups stay in their isolated state, the
  queue's interrupt stays moved and the governor stays at `performance`. The
  PM QoS request goes with the process: the kernel drops it when the file
  closes. A program ends its run by stopping the loop and returning
  through `main`. Running commpass with isolation again overwrites the cgroups
  again; manual recovery is deleting the `commpass` cgroup (`cgdelete`) and
  restoring the `cpuset.cpus` of `user.slice`. Avoid `kill -9` in
  long-running isolated deployments.
- **Permissions**. Creating a cgroup and narrowing the cpuset of `user.slice`
  need root. Without it, `CGroup::create` throws `EnvironmentError`
  (`cgroup-write`) in the `run()` prologue.
- **Thread-safety**. The CPU model is not synchronised; the instance's thread
  drives it (the `run()` prologue constructs and applies it).
- **Pre-isolated cores stay reserved under `IGNORE`**. Cores listed in
  `/sys/devices/system/cpu/isolated` (`isolcpus=`) are never chosen, and an
  explicit list naming one throws `ConfigError` (`isolation`). The operator
  reserved them for another workload. `PREFER` and `REQUIRE` choose them first instead.

## See also

- [Programming model → Timers](../programming-model/timers.md): the loop,
  its wait modes and the `this_thread::*` recipes.
- [API → `Commpass::run`](../api.md#run): the isolation prologue in
  context.
- [Reference → Glossary](../reference/glossary.md): short definitions
  of `IsolationLevel`, `async::this_thread`, `Placement`.
