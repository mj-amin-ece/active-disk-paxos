# NIC features & kernel introspection

!!! info "Source of truth"
    [`include/system/nic/network_interface.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/network_interface.h),
    [`include/system/nic/feature.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/feature.h),
    [`include/system/nic/rdma_port_rule.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/rdma_port_rule.h),
    [`include/system/nic/queue_interrupt.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/queue_interrupt.h),
    [`include/system/nic/xdp_support.h`](https://github.com/swystems/commpass/blob/main/include/system/nic/xdp_support.h),
    [`include/system/kernel.h`](https://github.com/swystems/commpass/blob/main/include/system/kernel.h),
    [`include/xdp/attach_mode.h`](https://github.com/swystems/commpass/blob/main/include/xdp/attach_mode.h),
    [`include/net/address/rdma_address.h`](https://github.com/swystems/commpass/blob/main/include/net/address/rdma_address.h)
    and their sources under `src/`.

`NetworkInterface` describes one NIC: its addresses, the RDMA port behind it,
its XDP support, its ethtool features and its flow steering. The local one is
described from the kernel and libibverbs when `LocalSystem` is built. A peer's
is rebuilt from the discovery record. The backends and the facade read it to
learn what the hardware can do.

## NetworkInterface

```cpp
class NetworkInterface {
  explicit NetworkInterface(int ifindex);             // described: the addresses, the RDMA port, the features
  explicit NetworkInterface(const std::string &ifname);
  static NetworkInterface remote(const net::MacAddress &, const net::IpAddress &, system::XdpSupport);  // from a record

  int                                ifindex()      const noexcept;  // 0 on a remote
  std::string                        name()         const;           // local only: if_indextoname on each call
  bool                               local()        const noexcept;
  bool                               is_xdp_supported()  const noexcept;  // xdp_support() != NONE
  system::XdpSupport                 xdp_support()  const noexcept;  // NONE until probed (local) or read from the record (remote)
  bool                               xdp_probed()   const noexcept;  // whether set_xdp_support ran
  void                               set_xdp_support(system::XdpSupport);  // local only; the facade stores the probe's result
  bool                               is_rdma_supported() const noexcept;        // a port is behind the interface
  bool                               is_rdma_atomic_supported() const noexcept; // the port's device serves one-sided atomics
  bool                               is_ethernet_active() const noexcept;       // an active Ethernet port of a hardware device
  bool                               is_rdma_ethernet() const noexcept;         // the port's link layer is Ethernet (local only)
  const std::string                 &rdma_device_name() const noexcept;
  const net::MacAddress             &mac()          const noexcept;
  const std::vector<net::IpAddress> &ips()          const noexcept;
  const net::IpAddress              &default_ip()   const;           // the first IPv4 address; throws without one
  const std::vector<net::RdmaPort>  &rdma_ports()   const noexcept;  // one at most
  const net::RdmaPort               &default_rdma_port() const;      // throws without a port
  const net::GidAddress             &default_gid()  const;           // the port's GID; throws without a port or a GID

  FeaturesMap                        features()     const noexcept;  // std::map<std::string, nic::Feature, std::less<>>
  std::optional<nic::Feature>        feature(nic::Feature::Type type) const noexcept;
  void                               set_feature(nic::Feature::Type type, bool active);  // ETHTOOL_SFEATURES

  std::optional<unsigned> add_ntuple(FlowType flow_type, union ethtool_flow_union value,
                                     union ethtool_flow_union mask, int action);
  void                    remove_ntuple(unsigned location) const;
  std::optional<unsigned> ntuple_rule_action(unsigned location) const;
  std::optional<unsigned> ntuple_rule_count() const;
  unsigned                rx_queue_count() const;   // combined, else rx, else 1
  unsigned                mtu() const;              // SIOCGIFMTU (local only): the AF_XDP payload limit follows it
  std::string             driver() const;           // ETHTOOL_GDRVINFO (local only): "" when the NIC has no driver info

  // what the RDMA capability blob of a record adds to a remote (the RDMA backend's hook calls these)
  void add_rdma_port(const net::RdmaPort &);
  void set_rdma_atomic(bool) noexcept;
  void set_ethernet_active(bool) noexcept;
  void set_rdma_ethernet(bool) noexcept;              // local only: the probe's word
};
```

The constructor first checks the index: it must be positive and name an
interface of the host (`if_indextoname`). Otherwise it throws
`EnvironmentError` (`no-interface`). The name constructor goes through
`if_nametoindex`. A name the host lacks is refused with the same code, and the
message gives the name back. The interface is move-only: the copy operations are
deleted and both move operations are the defaults.
`tests/unit/system/network_interface_move_test.cpp` pins that a moved
interface carries every field, and that an unknown name is refused with the name.

A call the kernel or the C library refuses throws with a message of one shape:
the interface, what could not be done, then the system's error, as in
`lo: cannot remove the ntuple rule at 7: Operation not permitted`. An index
without a name stands for the interface: `interface index 7: cannot find the
interface's name: No such device or address`. The same test file pins the
shape on the loopback, on an unknown name and on an unknown index.

Construction then runs three discovery steps in order. None needs a privilege.
The XDP probe is not one of them (see [below](#the-probe-and-the-dispatcher)).

1. `discover_addresses()` walks `getifaddrs(3)`. The `AF_PACKET` entry gives
   the MAC. Every `AF_INET` entry adds an IPv4 address; the first is
   `default_ip()`. A failed `getifaddrs` throws `EnvironmentError`
   (`no-interface`).
2. `discover_rdma_ports()` uses libibverbs. `describe_device_ports` opens one
   device at a time, queries it (`ibv_query_device`) and resolves its PCI path.
   For every port it queries (`ibv_query_port`), `gid_candidates` collects the
   GIDs that name this netdev. A port with candidates becomes `nic::PortFacts`
   and an `RdmaPort`. The facts: its number, whether it is active, whether its
   link layer is Ethernet, whether a GID names the netdev, whether its device
   sits on the netdev's PCI function. The netdev-to-port rule then keeps **one port**
   (`nic::choose_rdma_port` in `include/system/nic/rdma_port_rule.h`, a pure
   function over the facts). `rdma_ports()` has that one element,
   `default_rdma_port()` returns it, and `rdma_device_name()` and the atomic
   capability describe its device. The rule, in order:

      a. The port whose GID table names the cluster interface
         (`gid.ndev_ifindex == m_ifindex`, the kernel's GID-to-netdev
         attribution of RoCE GIDs). An active one wins over an inactive one;
         an inactive one is kept only when no port that names the netdev is
         active. This rule comes first for a VPI card. A cluster on its
         Ethernet netdev then runs on the Ethernet port, not on the InfiniBand
         port that shares the PCI function.
      b. Only when no GID names the netdev: the first active InfiniBand port
         on the netdev's PCI function. The PCI function is the canonical
         `/sys/class/net/<ifname>/device` compared with the canonical
         `/sys/class/infiniband/<ibdev>/device`. Native InfiniBand GIDs carry
         no `ndev_ifindex`, because they do not derive from a netdev, so an
         IPoIB interface reaches its port by this path. Only non-zero GIDs are
         kept: mlx4 lists 128 entries per InfiniBand port of which only
         `gid[0]` is set. A dual-port InfiniBand card is beyond this fallback.
         Both ports sit on the netdev's PCI function and no GID names either
         netdev, so `ib0` and `ib1` both reach the first active port.
      c. Otherwise no port: `is_rdma_supported()` is false.

      On the r320's ConnectX-3 VPI card, `enp8s0d1` gets port 2 (Ethernet,
      RoCE) and `ibp8s0` gets port 1 (InfiniBand). The choice is logged at
      INFO with the port, its device, its link layer, its state and the rule:
      `RDMA port 2 of mlx4_0 (Ethernet, active) chosen for enp8s0d1 by the
      rule: gid names the netdev`. The other rule reads `PCI function,
      InfiniBand under IPoIB`. `tests/unit/system/rdma_port_rule_test.cpp`
      pins the rule over a fabricated port table.

      The same pass records the device's one-sided-atomic capability and the
      port's link layer; see [below](#one-sided-atomic-capability).
3. `discover_features()` runs three ioctls: `ETHTOOL_GSSET_INFO` for the count
   of feature strings, `ETHTOOL_GSTRINGS` for their names and
   `ETHTOOL_GFEATURES` for the bitmap, read as up to 32 blocks of 32 bits. It
   builds the `FeaturesMap`: feature *i* of the strings is bit *i* of the
   bitmap, block `i / 32`, mask `1 << (i % 32)` (`nic::Feature::bit`). An
   unnamed bit is skipped. A refused ioctl throws `EnvironmentError`
   (`interface-query`); a request whose memory cannot be allocated throws
   `EnvironmentError` (`allocation`).

### The probe and the dispatcher

The facade probes the XDP support of the instance's interface only when a
decision needs the result, at most once per interface per process
(`xdp::probe_support`, [Mode discovery](xdp-codegen.md#mode-discovery)). It
stores the result with `set_xdp_support`. Until then `xdp_probed()` is false
and `xdp_support()` is `NONE`. The decisions that probe:

- At `init`, before discovery, so the record carries the result: when AF_XDP
  is a candidate, that is, asked for by `Options`, or automatic while
  `xdp::may_attach()` holds. A process without the privilege says so at INFO
  and runs over UDP or RDMA.
- Later, when a kernel-side routine is registered, when
  `is_kernel_action_supported()` is asked, or when the dispatcher is asked for.

A single node without kernel-side routines, or a UDP-only or RDMA-only
program, never probes and needs no root.

The interface does not own the `xdp::Dispatcher`. The facade does
(`Commpass::xdp_dispatcher()`): the first call probes, then builds the shared
dispatcher of the interface with `xdp::Dispatcher::shared(ifindex, mode)`. The
interface's one XDP program is shared by the kernel-side routines and the
AF_XDP socket. Nothing attaches to the interface until something asks for it.

### Default-GID selection

A RoCE port usually exposes several GIDs in its hardware GID table: RoCEv1 and
RoCEv2 entries, each in link-local and IP-based forms. `discover_rdma_ports()`
does **not** keep table index 0 blindly. `gid_candidates` walks the table with
`ibv_query_gid_ex`, up to `gid_tbl_len` entries. A GID is a candidate when its
`ndev_ifindex` is the interface's index. On an InfiniBand port on the netdev's
PCI function every non-zero GID is a candidate. `select_default_gid` then keeps
the best one as the port's GID (`RdmaPort::gid()`, `default_gid()`):

| Link layer  | Preference (best first)                                                                  |
|-------------|------------------------------------------------------------------------------------------|
| InfiniBand  | The first non-zero GID, at the lowest table index.                                       |
| RoCE        | RoCEv2 matching the cluster IP, then any RoCEv2, then RoCEv1 matching the cluster IP, then RoCEv1. |

The RoCE order matters. RoCEv1 is L2-only and RoCEv2 is IP-routable, so the
RoCEv2 entry is the only one that keeps working once a router sits between
peers. On a flat L2 segment either works. "Matching the cluster IP" means an
IPv4-mapped GID `::ffff:a.b.c.d` (RFC 4291: ten zero bytes, two `0xff` bytes,
the address) whose address equals `default_ip()`. RoCE traffic is then sourced
from the routable cluster IP. The addresses step runs before the RDMA step for
this reason. Among candidates of equal rank the first in table order wins.

The chosen GID is the one the `RdmaPort` holds and the one its wire form
advertises. Its **hardware GID-table index** is recorded on the `RdmaPort` as
[`gid_index()`](net.md#addresses), a `uint8_t`. Backends pass that index as
`ah_attr.grh.sgid_index` when building an address handle; see
[RDMA address handles](backends.md#address-handles). The index is local only
and is **not** serialised. Each node picks its own source GID from its own
table, so a peer never needs ours; on a deserialised port it reads 0.

### One-sided atomic capability

While describing a device, `describe_device_ports()` also reads whether the
device can serve **one-sided atomics** (RDMA CompareAndSwap and FetchAndAdd),
from the `ibv_query_device()` reply it already issued:

```cpp
const bool atomic = attr.atomic_cap != IBV_ATOMIC_NONE;
```

`IBV_ATOMIC_HCA` guarantees atomicity against other operations on the same
HCA. `IBV_ATOMIC_GLOB` also guarantees it against host-CPU accesses to the
same memory. Either is enough for RDMA-only CAS, so anything other than
`IBV_ATOMIC_NONE` counts as supported. The flag is `is_rdma_atomic_supported()`
and defaults to `false`: a host with no RDMA device, or whose devices never
matched this interface, reports `false`.

`atomic_cap` is a property of the **device**, not of a port. The flag and
`rdma_device_name()` are both recorded from the device of the port the rule
chose, so they describe the same device as `default_rdma_port()`. On a
single-HCA host this changes nothing. It matters on a host whose several IB
devices correlate to one netdev.

The flag is only ever set on a device that also contributed a port, so
`is_rdma_atomic_supported()` implies `is_rdma_supported()`. On a remote the
flag arrives inside the RDMA capability blob. The RDMA backend writes that blob
only when its interface has a port. The blob's parser adds the port before it
sets the flag, so the invariant holds by construction. See
[Serialization: DiscoveryRecord](serialization.md#discoveryrecord).

Unlike `gid_index()`, this flag **is** on the wire. The RDMA blob is 30 bytes:
the port's 20-byte image, one byte for the atomic capability, one byte for
`is_ethernet_active()`, then the arena geometry as four 16-bit numbers. After
discovery every node holds the flag for every peer and can decide
deterministically, cluster-wide, whether a one-sided atomic protocol is usable.

`is_ethernet_active()` says whether the chosen port is an active Ethernet
(RoCE) port of a hardware device: `link_layer == IBV_LINK_LAYER_ETHERNET` and
`state == IBV_PORT_ACTIVE`, and the device is not a software one. Soft-RoCE
`rxe*` and soft-iWARP `siw*` (`nic::is_software_rdma_device`) have no hardware
multicast group, so they read false. This flag is what a hardware multicast
group needs; the multicast decision reads it for every node.

`is_rdma_ethernet()` is the link layer alone: Ethernet rather than
InfiniBand, software devices included. It is local only, probed and not
carried, and it names the fabric on a record line. The test
`NetworkInterfaceFabric.TheLinkLayerIsNotTheMulticastFlag` in
`tests/unit/system/network_interface_move_test.cpp` keeps the two apart.

## Feature

```cpp
namespace nic {

inline constexpr int BITS_PER_FEATURE_BLOCK = 32;

class Feature {
  friend class NetworkInterface;
  Feature(bool active, bool available, int ethtool_index);   // private: built from ethtool's list
 public:
  struct Bit { int block; std::uint32_t mask; };            // where the feature sits in ethtool's bitmap
  Feature() = delete;

  bool active()    const noexcept;
  void set_active(bool active) noexcept;     // the in-memory value only, not the NIC
  bool available() const noexcept;
  int  index()     const noexcept;
  Bit  bit()       const noexcept;           // {index / 32, 1 << (index % 32)}

  class Type {
   public:
    enum Value : uint32_t {
      NTUPLE_FILTERS,
    };
    constexpr Type(Value value);                       // not explicit: a Value is a Type
    constexpr explicit operator Value() const noexcept;
    std::string_view to_string() const;                // the ethtool name: "rx-ntuple-filter"
  };
};

}  // namespace nic
```

A `Feature` mirrors one entry of `ethtool -k <ifname>`. The constructor is
private: only `NetworkInterface::discover_features()` builds one, and the
default constructor is deleted. `set_active()` only updates the in-memory
copy. `NetworkInterface::set_feature(type, active)` issues the ioctl
(`ETHTOOL_SFEATURES`, the equivalent of `ethtool -K <if> <feature> on|off`)
and then records the value. The request carries `bit().block + 1` blocks;
only the feature's block has a `valid` mask, so the others stay untouched.
`set_feature` throws `EnvironmentError` (`interface-query`) when the feature is
not available or the ioctl is refused, `EnvironmentError` (`allocation`) when
the request cannot be allocated, and `LogicError` (`remote-interface`) on a
remote. `feature(type)` looks the type's ethtool name up in the map and
returns nothing when the NIC's list lacks it.

One feature type is modelled, the one commpass acts on:

| `Feature::Type`           | What commpass uses it for                                                                        |
|---------------------------|--------------------------------------------------------------------------------------------------|
| `NTUPLE_FILTERS`          | Whether the NIC takes ntuple rules (`rx-ntuple-filter`). Required for `add_ntuple` (flow steering). |

`to_string()` throws `LogicError` (`internal`) on a value that is no type. Add a
new feature as a new enumerator and its ethtool name in `to_string()` when a
backend needs to query a new ethtool key.

## Flow steering: `add_ntuple`

```cpp
enum class FlowType : uint32_t {
  TCPv4 = TCP_V4_FLOW, UDPv4 = UDP_V4_FLOW, SCTPv4 = SCTP_V4_FLOW,
  AHv4  = AH_V4_FLOW,  ESPv4 = ESP_V4_FLOW,
  TCPv6 = TCP_V6_FLOW, UDPv6 = UDP_V6_FLOW, SCTPv6 = SCTP_V6_FLOW,
  AHv6  = AH_V6_FLOW,  ESPv6 = ESP_V6_FLOW,
  IP_USER = IP_USER_FLOW, IPv4 = IPV4_FLOW, IPv6 = IPV6_FLOW,
  Ethernet = ETHER_FLOW,
};

std::optional<unsigned> add_ntuple(FlowType flow_type,
                                   union ethtool_flow_union value,
                                   union ethtool_flow_union mask,
                                   int action);           // the rule's location, or nothing without ntuple filters
void remove_ntuple(unsigned location) const;              // ETHTOOL_SRXCLSRLDEL
std::optional<unsigned> ntuple_rule_action(unsigned location) const;  // ETHTOOL_GRXCLSRULE: the rule's queue
std::optional<unsigned> ntuple_rule_count() const;        // ETHTOOL_GRXCLSRLCNT
unsigned rx_queue_count() const;                          // ETHTOOL_GCHANNELS
unsigned mtu() const;                                     // SIOCGIFMTU
std::string driver() const;                               // ETHTOOL_GDRVINFO
```

`add_ntuple` wraps the `ETHTOOL_SRXCLSRLINS` ioctl (the equivalent of
`ethtool -N <if> flow-type … action <queue>`). It steers the matching packets
to one RX queue of the NIC. It asks for location 0 and returns the location
the driver placed the rule at. When the NIC has no ntuple filters (the
feature is missing or unavailable) it returns nothing without touching the
NIC. When the feature is available but off, it turns it on first. A refused
ioctl throws `EnvironmentError` (`interface-query`).

The other ioctls: `remove_ntuple(location)` deletes a rule
(`ethtool -N <if> delete <location>`) and throws `EnvironmentError`
(`interface-query`) when refused. `ntuple_rule_action(location)` reads the
rule's queue back; it returns nothing when the rule drops (`RX_CLS_FLOW_DISC`)
or cannot be read. `ntuple_rule_count()` is the NIC's rule count, nothing
without ntuple filters, a throw when refused. `rx_queue_count()` is the
combined channel count, else the rx count, else 1; a refused `ETHTOOL_GCHANNELS`
(veth, the loopback) also reads 1. `mtu()` throws `EnvironmentError`
(`interface-query`) when refused. `driver()` returns `""` when refused: the
loopback has no driver info. Every one of them throws
`LogicError` (`remote-interface`) on a remote interface.

Who reads them:

- `Commpass::init` refuses a configured queue the NIC lacks with `ConfigError`
  (`queues`), from `rx_queue_count()`.
- The AF_XDP backend resolves its queue set from the request, from whether
  the NIC steers (`ntuple_rule_count().has_value()`) and from
  `rx_queue_count()` (`afxdp::resolve_queue_set`). A steered set installs the
  port rule (`backends::port_rule`) to its one queue; when a NIC that takes rules
  refuses this one, the backend throws `ConfigError` (`queues`). The
  location is kept and the rule removed at destruction with `remove_ntuple`,
  a WARNING when that is refused. See
  [Backends: AF_XDP, the queue set](backends.md#queue-set).
- The UDP backend installs the same rule only when the configuration names a
  queue, and removes it at destruction.
- The AF_XDP backend takes its payload limit from `mtu()`. Both datagram
  backends refuse an arena slot above the MTU with `ConfigError`
  (`slot-exceeds-mtu`).
- `tests/privileged/backends/afxdp_steering_privileged_test.cpp` reads
  `ntuple_rule_count()` before and after a backend's life and
  `ntuple_rule_action()` of the steering location.

## The queue's interrupt {#queue-interrupt}

`include/system/nic/queue_interrupt.h`:

```cpp
std::vector<unsigned> device_irqs(const std::filesystem::path &sysfs_root, const std::string &interface);
std::optional<unsigned> queue_irq(const std::filesystem::path &sysfs_root, const std::filesystem::path &proc_root,
                                  const std::string &interface, const std::string &driver, unsigned queue);

class IrqAffinity {   // one vector's affinity set for the object's life; the list in force before is written back
 public:
  IrqAffinity(unsigned irq, std::span<const unsigned> cores, const std::filesystem::path &proc_root = "/proc");
  ~IrqAffinity();                           // restores; a refused write is a WARNING
  IrqAffinity(IrqAffinity &&other) noexcept;  // the hold moves; the moved-from one restores nothing
  unsigned irq() const noexcept;
  const std::string &before() const noexcept;
};

struct InterruptPlan {    // what run()'s prologue knows
  IsolationLevel level{IsolationLevel::NONE};
  std::vector<unsigned> cores;        // the instance's cores
  std::vector<unsigned> kept_free;    // the siblings kept free
  unsigned total_cores{0};
  std::optional<unsigned> queue;      // the configured queue
  bool spins{false};                  // whether the loop spins
};

void place_interrupts(const InterruptPlan &plan, const std::string &interface, const std::string &driver,
                      std::vector<IrqAffinity> &holds, const std::filesystem::path &sysfs_root = "/sys",
                      const std::filesystem::path &proc_root = "/proc");
```

`device_irqs` lists the device's vectors, ascending, from
`/sys/class/net/<if>/device/msi_irqs`. The list is empty for a virtual NIC or
the loopback. `queue_irq` finds the vector of RX queue `queue` by the driver's
naming of the action under `/proc/irq/<n>/`:

| Driver                  | The action name of queue `q`  |
|-------------------------|-------------------------------|
| `mlx5*`                 | `mlx5_comp<q>@…`              |
| `mlx4*`                 | `mlx4-<q+1>@…`                |
| `virtio_net`            | `virtio<n>-input.<q>`         |

It returns nothing for a driver the table does not know, a device without
vectors, or a queue without a vector of its own. The VM's virtio shares one
vector among its queues.

`IrqAffinity` writes `/proc/irq/<n>/smp_affinity_list` as an interval list
(`0-1,3`, the kernel's own form) and keeps the list in force before. It throws
`EnvironmentError` (`interrupt`) when the list cannot be read or the write is
refused (no root, a vector the kernel manages). The destructor writes the old
list back and logs a WARNING when refused. The roots are injectable, so
`tests/unit/system/queue_interrupt_test.cpp` reads a made-up host.

`place_interrupts` does nothing under `IsolationLevel::NONE` or without cores.
A device without vectors is one WARNING when a queue is configured. With a
configured queue:

- The queue's vector goes on the loop's core (the first of the set) when the
  loop blocks or polls, so the wake-up is local.
- It goes on the set's last core when the loop spins and the set has two cores
  or more.
- It stays where the host has it when the loop spins on its only core: a
  spinner needs no wake-up, and the handler on that core would preempt it.
- A queue without a vector of its own, or a vector the kernel refuses to move,
  is one WARNING.

Under `HIGH_PERFORMANCE` every other vector of the device is moved off the
instance's cores and the siblings it keeps free, onto the rest of the host.
The queue's vector, moved or refused, is skipped by this pass. A refused move
ends the pass with a WARNING; the count moved is logged at INFO.

`run()` calls it in its prologue, after the placement
([CPU & isolation: IsolationLevel](isolation.md#isolationlevel)). The queue is
the configured one when the configuration names exactly one queue; `spins` is
whether the power level is `HIGH_THROUGHPUT`. The holds live in the instance
(`irq_holds`), declared after the placement so they are restored before the
cgroups; a refusal in the prologue clears them before it is rethrown. The
tuning play (`ansible/roles/nic_tuning`, `nic_tuning_queues: single`) pins
every NIC interrupt to CPU 0 as the host's default. The instance's rule
overrides it for the one queue while the process runs.

The ntuple rule a queue needs is the datagram backends' (`backends::port_rule`
in `include/backends/port_rule.h`): the UDPv4 destination port of this
process, every other field wild. AF_XDP installs it whenever its set is
steered; UDP only when the configuration names a queue.
`NetworkInterface::ntuple_rule_action(location)` reads a rule's queue back.

## Kernel introspection

```cpp
class KernelVersion {
  explicit KernelVersion();                                   // 0.0.0
  explicit KernelVersion(const std::string &&version);        // "6.1.0-13-amd64": the first three dot-separated numbers
  explicit KernelVersion(int major, int minor = 0, int patch = 0);
  std::string to_string() const;                              // the text it was parsed from, or "major.minor.patch"
  std::strong_ordering operator<=>(const KernelVersion &other) const noexcept;  // by (major, minor, patch)
  bool operator==(const KernelVersion &other) const noexcept;
  std::strong_ordering operator<=>(const std::string &version) const;         // version >= "5.7"
  bool operator==(const std::string &version) const;
};

class Kernel {
  Kernel();                          // uname(2); throws EnvironmentError (host-query) when it fails
  KernelVersion version() const;
};
```

`Kernel` is a member of `LocalSystem`, built with it. It reads `uname(2)` and
parses `release` into major, minor and patch: the first three dot-separated
numbers, so `6.6.4-arch1-1` is 6.6.4 and the suffix plays no part in the
order. `to_string()` keeps the text. A field that is not a number throws
`std::invalid_argument`, one past `int` throws `std::out_of_range`, both out of
`std::stoi`. `tests/unit/system/kernel_version_test.cpp` pins the parse and
the order.

Its one consumer is the AF_XDP kernel rule in
`include/backends/afxdp/kernel_rule.h`, `afxdp_kernel_warning(driver,
running)`. On the `mlx5_core` driver (`NetworkInterface::driver()`) a kernel
before `MLX5_AFXDP_MIN_KERNEL`, 6.17, panics in `mlx5e_post_rx_wqes` when the
fill ring runs dry. The AF_XDP backend logs that warning at construction; other
drivers and newer kernels are quiet. It is a warning, not a refusal: the rule
names a driver bug, and the provisioning play installs that kernel on
CloudLab.

Kernel-feature support is determined by libbpf runtime probes, once per
`LocalSystem` and cached. `LocalSystem::is_xdp_supported()` is
`libbpf_probe_bpf_prog_type(BPF_PROG_TYPE_XDP, …)` and
`libbpf_probe_bpf_prog_type(BPF_PROG_TYPE_EXT, …)`, both returning 1: the
dispatcher's slots are replaced with `freplace`.
`LocalSystem::is_af_xdp_supported()` is
`libbpf_probe_bpf_map_type(BPF_MAP_TYPE_XSKMAP, …)`. Without the privilege
they return false, which is what the record then carries in the two bits of
its `backends` byte. The kernel's configuration file is not read.

## XDP support modes

```cpp
// include/system/nic/xdp_support.h: what the record carries (the kernel's XDP_FLAGS_*_MODE values)
enum class system::XdpSupport : std::uint32_t { NONE = 0, SKB = 1U << 1, DRV = 1U << 2, HW = 1U << 3 };

// include/xdp/attach_mode.h: the probe
enum class xdp::AttachMode : std::uint32_t { SKB = XDP_FLAGS_SKB_MODE, DRV = XDP_FLAGS_DRV_MODE, HW = XDP_FLAGS_HW_MODE };
inline constexpr std::array<AttachMode, 3> ATTACH_MODES_BEST_FIRST{AttachMode::HW, AttachMode::DRV, AttachMode::SKB};
inline constexpr int BUSY_ATTEMPTS = 40;
inline constexpr std::chrono::milliseconds BUSY_PAUSE{25};

system::XdpSupport probe_support(int ifindex, bool fresh = false);
bool may_attach() noexcept;                                   // CAP_NET_ADMIN and (CAP_BPF or CAP_SYS_ADMIN)
void record_attached(int ifindex, system::XdpSupport mode);   // the dispatcher's word to the probe
void forget_attached(int ifindex);
std::size_t probe_attempts(int ifindex) noexcept;             // how many times the interface was really probed
std::span<const std::uint8_t> probe_program() noexcept;       // the probe program's ELF bytes
```

| Mode  | Meaning                                                |
|-------|--------------------------------------------------------|
| `SKB` | The generic mode: the program runs in the network stack. |
| `DRV` | The native mode: the program runs in the driver.       |
| `HW`  | Offloaded to the NIC.                                  |

The probe tries them best first: `HW`, then `DRV`, then `SKB`.

`xdp::probe_support(ifindex)` attaches and detaches a trivial program that
returns `XDP_PASS`. The program is compiled from `src/xdp/probe.c` at build
time and embedded; its entry is `xdp_main`. For `HW` the program's `ifindex`
is set before it is loaded. The first mode that attaches is the result, `NONE`
when none does. A load refused with `EPERM` in the last mode, or an attach
refused with `EPERM`, throws `EnvironmentError` (`xdp-attach`): permission
denied, run as root. One probe per interface per process: the result is cached
and every later call returns it. `fresh` probes again and refreshes the cache;
a throw is not cached. `may_attach()` reads the effective capability set from
`/proc/self/status`: `CAP_NET_ADMIN` with `CAP_BPF` or `CAP_SYS_ADMIN`, which
root has. When the file cannot be read, the privilege follows the user
(`geteuid() == 0`). The facade asks it before probing when the backend is
automatic.

An attach to an interface another program already holds fails with `EBUSY`
or `EEXIST` in every mode. The probe retries for one second, 40 attempts 25 ms
apart. Two processes starting on one host probe the same interface at the same instant,
and each holds its probe program for microseconds: a transient busy. A program
that stays for the whole window makes the probe throw `EnvironmentError`
(`xdp-attach`) with `busy_interface_message`: the program id, the interface and the
window. It is never read as "no XDP support", which would cost the instance
AF_XDP and its kernel-side routines silently. The dispatcher's attach waits the
same window before the same refusal. After its link is attached the dispatcher
calls `record_attached`, and `forget_attached` before the link goes. A probe
that meets this process's own dispatcher therefore returns the dispatcher's
mode at once instead of waiting the window out. This matters because the
embedded dispatcher attaches in a millisecond, inside or ahead of a probe
another thread runs.

The discovery record carries `XdpSupport` as 4 bytes at offset 16, after the
version, the role, the port, the position, the MAC and the IP. The values are
the kernel's flag values, asserted in `attach_mode.h` and pinned by
`tests/unit/discovery/record_test.cpp`. The dispatcher is built with
`xdp_support()`.

## Cross-references

- Used by the AF_XDP backend (flow steering, the queue set, the MTU):
  [Backend implementations](backends.md#af_xdp).
- The dispatcher the facade owns: [XDP architecture](xdp.md).
- Discovered as part of `LocalSystem` construction:
  [Cluster & systems](cluster.md).
- Kernel-feature requirements summarised at install time:
  [Getting Started: Installation](../getting-started/installation.md#kernel-features).
