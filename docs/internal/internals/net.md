# Network types

!!! info "Source of truth"
    [`include/net/frame.h`](https://github.com/swystems/commpass/blob/main/include/net/frame.h),
    [`include/net/position.h`](https://github.com/swystems/commpass/blob/main/include/net/position.h),
    [`include/net/packet.h`](https://github.com/swystems/commpass/blob/main/include/net/packet.h),
    [`include/net/frame_filter.h`](https://github.com/swystems/commpass/blob/main/include/net/frame_filter.h),
    [`include/net/oob_header.h`](https://github.com/swystems/commpass/blob/main/include/net/oob_header.h),
    [`include/net/wire.h`](https://github.com/swystems/commpass/blob/main/include/net/wire.h),
    [`include/net/socket.h`](https://github.com/swystems/commpass/blob/main/include/net/socket.h),
    [`include/net/address/`](https://github.com/swystems/commpass/tree/main/include/net/address),
    [`include/net/header/`](https://github.com/swystems/commpass/tree/main/include/net/header),
    [`src/net/`](https://github.com/swystems/commpass/tree/main/src/net).

These types appear in every public callback and every backend
implementation. They are thin wrappers over kernel structs: the goal is to
make raw memory readable without copying. `net/` depends on nothing in
`system/`: a frame names its sender by position, and the cluster resolves
the position when a name or an address is wanted.

## Frame

```cpp
template<typename Storage = mem::ViewBuffer>
  requires mem::Buffer<Storage>
class Frame {
  Frame(Position sender, Packet<Storage> &packet);    // nobody owns it: not takable
  Frame(Position sender, Packet<Storage> &&packet);   // the same, the packet moved in
  Frame(Position sender, Packet<Storage> &packet, SlotOwner &owner, std::size_t slot,
        const std::shared_ptr<std::atomic<bool>> *alive = nullptr);   // a backend's: takable; alive is the owner's liveness token

  Position                      sender() const;
  std::uint16_t                 tag() const;       // the frame header's tag
  Storage                      &buffer();
  const Storage                &buffer() const;
  Packet<Storage>              &packet();
  const Packet<Storage>        &packet() const;

  template<typename T> T       &get();             // the body, after the headers
  template<typename T> const T &get() const;

  std::size_t                   slot() const;
  bool                          takable() const;   // an owner, not forbidden, not taken yet
  bool                          taken() const;     // what the backend reads after the callback
  void                          forbid_take();     // the routine table's mark for a tag an ack re-sends
  Held                          take()             // once: LogicError taken-twice / frame-not-takable
    requires std::same_as<Storage, mem::ViewBuffer>;
};

class SlotOwner {                                  // what a Held releases through; backends::Backend implements it
  virtual void release(std::size_t slot) noexcept = 0;
};

class Held {                                       // movable, not copyable; the destructor releases the slot once
  Position                       sender() const;
  std::size_t                    slot() const;
  bool                           owner_alive() const;   // the owner's liveness token; true for an owner without one
  Packet<mem::ViewBuffer>       &packet();
  const Packet<mem::ViewBuffer> &packet() const;
  template<typename T> T        &get();
  template<typename T> const T  &get() const;
};
```

A `Frame` pairs a *sender* with a *packet* (the bytes plus a header offset).
The sender is a `net::Position`: the index of the node in the peer list
sorted by (IPv4 address, UDP port), self included
([Cluster → Positions](cluster.md#positions-the-one-per-remote-key)). Every
node computes the same number for every peer because every node has the same
list. A position is a 16-bit value whose default is `Position::UNKNOWN`;
`index()` is the table subscript and `known()` says whether it was assigned.
It prints as its number through fmt and hashes as its number, so it keys maps
and logs alike. The record behind a sender is
`cluster.remote(frame.sender())`, looked up only when a name or an address is
wanted.

The buffer parameter selects the lifetime model:

- `Frame<mem::ViewBuffer>` (the default) borrows backend-owned memory: what
  `Backend::poll` hands a `FrameSink`, and what the routine table dispatches.
  It is valid only inside the sink or the routine, unless the routine
  **takes** it.
- `Frame<mem::OwnedBuffer>` owns its bytes, for a program that copies a frame
  to keep it (`mem::OwnedBuffer::copy`). The library never returns one, and
  `take()` exists for `Frame<mem::ViewBuffer>` alone.

A routine that declares the frame as its update's third parameter may take it
([Communication → Lambda signatures](../programming-model/communication.md#lambda-signatures)).
`frame.take()` returns a `net::Held`: the slot stays the holder's until the
`Held` dies. Its destructor hands the slot back to the backend through
`net::SlotOwner::release`, and the backend re-posts it then. After the callback
the backend reads one flag, `taken()`: it re-posts a slot it still owns and
never one it does not. There is no reference count and no copy.

Not every frame is takable. A frame built from a packet alone has no owner.
The routine table marks the frames of a tag an `ack` re-sends with
`forbid_take()`, since the re-send owns them. `take()` on either throws
`LogicError` (`frame-not-takable`); a second `take()` throws `LogicError`
(`taken-twice`). `takable()` says in advance whether a take would succeed.

The release is the loop thread's: the backend records the thread that delivers
its first frame, and honours a release from that thread alone. A `Held`
destroyed on another thread does not release its slot. That release is counted
(`Backend::Stats::leaked_releases`), logged as a warning, and reported again at
exit. A `Held` that outlives its backend releases nothing: it knows through the
owner's liveness token, `owner_alive()`, and logs a warning instead. The
backend's destructor says how many slots were still held.

A held frame is read, not re-sent. A transmit of its packet throws
`LogicError` (`held-frame-sent`) on every backend. Its slot would otherwise go
to the TX ring or a re-send request while the holder reads it. A routine that
batches keeps a vector of `Held` and releases by dropping them.

`get<T>()` skips the headers and reinterprets the body as `T`. It throws
`LogicError` (`out-of-range`) when the frame is shorter than the headers plus
`sizeof(T)`. The routine table runs one length check per frame against the
payload type's size before any routine, so a typed routine never sees the
throw. A program's own sink reads a typed payload the same way; a routine gets
the reference directly:

```cpp
struct Sink : public backends::FrameSink {
  void operator()(net::Frame<> &frame) override {
    auto &p = frame.get<Payload>();   // the body, after the headers
    // …
  }
} sink;
(void) backend.poll(8, sink);
```

## Packet

```cpp
template<typename Storage>
  requires mem::Buffer<Storage>
class Packet : public Storage {
  template<typename HT = HeadersTuple<>>
  static Packet<Storage> create(Storage &&bytes);
  template<typename HT = HeadersTuple<>>
  static Packet<Storage> create(Storage  &bytes);
  explicit Packet(Storage &&bytes, std::size_t header_bytes);
  explicit Packet(Storage  &bytes, std::size_t header_bytes);

  Storage       &buffer();
  const Storage &buffer() const;
  Storage        to_buffer();                 // moved out: the packet is spent
  std::size_t    header_bytes() const;        // size() is Storage's

  template<typename T>       T &get_body();
  template<typename T> const T &get_body() const;

  template<typename Hdr, typename HeadersTuple>
                           Hdr &get_header();
};

template<typename Storage>       FrameHeader &frame_header(Packet<Storage> &);   // the last eight bytes of the headers
template<typename Storage> const FrameHeader &frame_header(const Packet<Storage> &);
```

A `Packet<Storage>` is `Storage` plus a recorded `header_bytes`, so it
satisfies the buffer concept itself. `get_body<T>()` returns the bytes after
the headers cast to `T`. `get_header<Hdr, HT>()` returns the bytes at
`HT::offset<Hdr>()` cast to `Hdr`. Both read through the buffer's own
`get<T>(offset)`, which throws `LogicError` (`out-of-range`) when the bytes do
not fit. `to_buffer()` moves the buffer out and spends the packet.

The static `create<HT>()` factories take a `HeadersTuple` and use `HT::size`
as the length of the headers. `frame_header(packet)` is the frame header of a
packet a backend built or received: the last eight bytes of its headers. It
throws `LogicError` (`out-of-range`) when the headers have no room for one.

```cpp
using Layout = HeadersTuple<EthernetHeader, IpHeader, UdpHeader, FrameHeader>;
auto packet  = Packet<ViewBuffer>::create<Layout>(std::move(buf));
auto &eth = packet.get_header<EthernetHeader, Layout>();
auto &p   = packet.get_body<MyPayload>();
```

## Frame header

```cpp
struct FrameHeader {                                               // include/net/header/frame_header.h, packed
  static constexpr std::size_t  size    = COMMPASS_FRAME_HDR;      // 8, from include/net/header/frame_wire.h
  static constexpr std::uint8_t MAGIC   = COMMPASS_FRAME_MAGIC;    // 0xC5
  static constexpr std::uint8_t VERSION = COMMPASS_FRAME_VERSION;  // 1
  std::uint8_t  magic;                                             // 0xC5
  std::uint8_t  version;                                           // 1
  std::uint16_t tag_be;                                            // the payload type's tag, meta::tag_of<T>()
  std::uint16_t sender_be;                                         // the sender's Position
  std::uint16_t length_be;                                         // the payload's bytes

  bool          valid() const;                                     // the magic and the version are this library's
  std::uint16_t tag() const;                                       // host order
  Position      sender() const;
  std::uint16_t length() const;
  FrameHeader  &set_tag(std::uint16_t tag);                        // written in network order
  FrameHeader  &set_sender(Position sender);
  FrameHeader  &set_length(std::uint16_t length);
};
```

Eight bytes in network byte order, in front of every payload on every backend,
after the transport headers. A packet from `create_packet` carries a header
with the magic and the version set and the tag 0. `send<T>` writes the tag:
`meta::tag_of<T>()`, the FNV-1a hash of the type's name folded to 16 bits. A
program specialises `meta::payload_tag<T>` to pin a tag by hand. `send`,
`broadcast` and `multicast` stamp the sender and the length
(`Backend::stamp`), so a re-sent received frame (an ack, an echo) names the
echoing node.

The receiver hands the routine exactly `length` bytes after the headers: the
packet it builds is a slice of the headers plus `length`. It takes the sender
from the header on every backend and checks it against the endpoint. The UDP
and AF_XDP backends compare it with the position of the source address and
port (`Cluster::discovered_position(ip, port)`). The RDMA backend compares it
with the peer of the queue pair the frame arrived on, and drops its own group
loopback on the multicast queue pair. A frame whose sender disagrees is
counted as foreign and dropped.

`net::classify(data, nbytes, cluster_size)` (`include/net/frame_filter.h`)
tells the three kinds of datagram the data port receives apart. A payload of
eight bytes or more starting with `0xC5` is a frame when three checks pass: a
valid header, a sender below `cluster_size`, a length the bytes cover. One
failing check makes it foreign. Any other payload is a bootstrap straggler
when it starts with the out-of-band header (`is_bootstrap_straggler`), and
foreign otherwise. Every backend counts stragglers and foreign datagrams
(`Stats::stragglers`, `Stats::foreign`) and drops them.

The out-of-band header (`OobHeader`, `include/net/oob_header.h`) is the eight
bytes every discovery or exchange datagram starts with. It holds a 32-bit
magic, a 16-bit version, the bootstrap phase and a flag, in native byte order.
The magic is `0x434F4D50` ("COMP") and doubles as an endianness sentinel; the
version is 7. The phase is `DISCOVERY` (0) or `EXCHANGE` (1); the flag is
`OOB_FLAG_INITIAL` (0) or `OOB_FLAG_REPLY` (1). Its first byte on the wire is
the magic's low byte in native order: `0x50` on a little-endian host, `0x43`
on a big-endian one, never `0xC5`. That byte is how the data plane tells a
frame from a straggler on the port they share. The bootstrap loops accept a
header of their own phase (`oob_header_accept`); the data plane recognises a
header of either phase (`oob_header_is_ours`). The header and its checks:
[Serialization → The out-of-band header](serialization.md#the-out-of-band-header).

The kernel-side programs match the same magic and version and the process's
UDP port (`is_commpass_frame`), then the tag of the routine's payload type,
then read the payload. The three wire facts (the size, the magic, the version)
are one plain-C definition, `include/net/header/frame_wire.h`. The C++ header,
the generated programs (through the constants of `FrameHeader`) and the
embedded AF_XDP redirect (`src/xdp/socket_redirect.c`, which includes it)
share that definition.

## HeadersTuple

`include/net/header/headers.h` exposes a tiny compile-time list:

```cpp
template<typename... Hdrs>
struct HeadersTuple {
  static constexpr std::size_t size = (Hdrs::size + ...);

  template<typename Hdr>
  static constexpr std::size_t offset();   // the sizes of the headers before Hdr, summed
};
```

Each backend declares its wire layout as a `HeadersTuple`, always ending
with the [frame header](#frame-header):

| Backend            | Headers                                                                  | Bytes |
|--------------------|--------------------------------------------------------------------------|-------|
| UDP                | `HeadersTuple<FrameHeader>`. The kernel adds Ethernet, IPv4 and UDP.     | 8     |
| AF_XDP             | `HeadersTuple<EthernetHeader, IpHeader, UdpHeader, FrameHeader>`.        | 50    |
| RDMA UC            | `HeadersTuple<FrameHeader>`.                                             | 8     |
| RDMA multicast     | `HeadersTuple<GRHeader, FrameHeader>`. The fabric prepends the GRH.      | 48    |
| io_uring (example) | `HeadersTuple<FrameHeader>`. The kernel adds Ethernet, IPv4 and UDP.     | 8     |

`offset<Hdr>()` is `static_assert`-ed against the tuple membership: an
unknown header is a compile error. `HeadersTuple<>` is the empty layout: a
size of 0, the payload at the start of the buffer.

## Header

```cpp
template<typename Hdr>
class Header {
  static constexpr std::size_t size = sizeof(Hdr);
  static constexpr std::size_t serialized_size = size;
  using header_type = Hdr;

  Header();
  explicit Header(const Hdr &header);
  explicit Header(Hdr &&header) noexcept;

  Hdr       &get();
  const Hdr &get() const;
};
```

`Header<T>` is a transparent C++ wrapper around a kernel C struct, copied and
moved as the struct is: its special members are the defaults. Each concrete
header type is `static_assert`-ed transparent (`utils::is_transparent_v`):
standard layout and the size of the struct, so a `reinterpret_cast` between
the wrapper and the C struct is well defined. Every setter returns the header,
so the calls chain; `get()` reaches a field the wrapper has no accessor for.

| Wrapper          | C struct  | Bytes | Notable methods                                                                                                       |
|------------------|-----------|-------|-----------------------------------------------------------------------------------------------------------------------|
| `EthernetHeader` | `ethhdr`  | 14    | `set_from(MacAddress)`, `set_to(MacAddress)`, `set_type(uint16_t)`, `from()`, `to()`, `reset()`.                      |
| `IpHeader`       | `iphdr`   | 20    | `set_from`, `set_to`, `set_protocol`, `set_total_length`, `checksum()`, `from()`, `to()`. `reset()` zeroes the header, then sets version 4, `ihl` 5 and TTL 64. |
| `UdpHeader`      | `udphdr`  | 8     | `set_source_port`, `set_dest_port`, `set_len`, `source_port()`, `dest_port()`, `len()`, `csum()`, `reset()`. No setter touches the checksum field. |
| `GRHeader`       | `ibv_grh` | 40    | `source()`, `destination()` (GIDs), `reset()`. `GRH_BYTES` pins the size to the 40 of the specification.              |

The IPv4 header checksum (`ip_fast_csum`) is the one's-complement sum RFC
1071 defines, in the arithmetic of Linux's `lib/checksum.c`
(`detail::ones_complement_sum`, `fold_to_half_word`). Every mask and shift is
named in
[`ip_header.h`](https://github.com/swystems/commpass/blob/main/include/net/header/ip_header.h).
`IpHeader::checksum()` zeroes the field and computes the sum over the header
as it stands, so it is called after every other field is set. The AF_XDP
backend computes it for every frame it builds: a strict receiver drops a frame
without it, and a NIC with `tx-checksum-ipv4` would overwrite it. There is no
software UDP checksum: the AF_XDP backend leaves the field at zero, which is
"no checksum" for UDP over IPv4 and every receiver accepts.

## Addresses

`include/net/address/address.h` defines a generic
`template<size_t N> class Address` holding `std::array<uint8_t, N>`. It is a
plain value with no vtable, read through `bytes()`. It is compared by its bytes
(`operator==` is the default) and hashed by them (`std::hash` is specialised
for the base and each concrete address). Each concrete address has its own
constructors from a span of bytes, from a pointer and from text, and its own
`to_string`; the base has no text form. A text that does not parse throws
`ConfigError` (`invalid-address`).

| Class        | Width    | Header                                                                                                 | Notable                                                                                                                                                                                      |
|--------------|----------|--------------------------------------------------------------------------------------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `IpAddress`  | 4 bytes  | [`ip_address.h`](https://github.com/swystems/commpass/blob/main/include/net/address/ip_address.h)      | `from_network_u32` / `from_host_u32`, `get_network_u32` / `get_host_u32`, `is_multicast()` (224.0.0.0/4). `to_string` formats through `inet_ntop` into a local buffer. Constants `IpAddress::ANY` and `IpAddress::BROADCAST`. |
| `MacAddress` | 6 bytes  | [`mac_address.h`](https://github.com/swystems/commpass/blob/main/include/net/address/mac_address.h)    | A brace list of six bytes is a constructor too. `to_string` uses `ether_ntoa`. `MacAddress::BROADCAST`.                                                                                       |
| `GidAddress` | 16 bytes | [`rdma_address.h`](https://github.com/swystems/commpass/blob/main/include/net/address/rdma_address.h)  | An RDMA GID. Text in and out is IPv6 notation (`inet_pton`, `inet_ntop`).                                                                                                                     |
| `LidAddress` | 2 bytes  | same                                                                                                   | An alias for `uint16_t`: the InfiniBand LID, 0 on RoCE.                                                                                                                                       |
| `RdmaPort`   | n/a      | same                                                                                                   | A value: `port_index()`, `lid()`, `gid()` (one default GID, or none), `gid_index()`. 20 bytes on the wire.                                                                                      |

`RdmaPort` is the value a node advertises for one RDMA port: `port_index()`,
`lid()` and `gid()`. The GID is a `std::optional`: one default GID, or none
when the port advertises no GID. `gid_index()` is the position of that GID in
the local hardware GID table (`ah_attr.grh.sgid_index`); it is local only, not
serialised, and 0 on a port read back from the wire. The value is immutable:
its members are `const` and assignment is deleted. Its 20-byte wire form is in
[Serialization → RdmaPort](serialization.md#rdmaport).

## Socket

```cpp
class Socket {
  Socket(int domain, int type, int protocol);
  Socket(const Socket &other);          // dup(2) the fd
  Socket(Socket &&other) noexcept;      // steal the fd
  ~Socket();                            // close(2) if owned

  void bind(uint16_t port, const net::IpAddress &address = IpAddress::ANY) const;
  void bind_to_device(unsigned ifindex) const;                           // SO_BINDTODEVICE by interface index
  static bool unprivileged_bind_to_device() noexcept;
  void set_broadcast(bool active) const;                                 // SO_BROADCAST
  void join_multicast(const IpAddress &group, unsigned ifindex) const;   // IP_ADD_MEMBERSHIP
  void leave_multicast(const IpAddress &group, unsigned ifindex) const;  // IP_DROP_MEMBERSHIP
  void set_multicast_interface(unsigned ifindex) const;                  // IP_MULTICAST_IF
  void set_multicast_loop(bool active) const;                            // IP_MULTICAST_LOOP
  void set_multicast_ttl(int hops) const;                                // IP_MULTICAST_TTL
  void set_receive_timeout(std::chrono::microseconds timeout) const;     // SO_RCVTIMEO
  int  set_receive_buffer(int bytes) const;                                 // the kernel's readback
  int  set_send_buffer(int bytes) const;
  int  fd() const noexcept;
};
```

An RAII wrapper around a socket file descriptor. The copy constructor calls
`dup(2)`, so each instance owns its own descriptor; the move constructor
steals it. `~Socket` closes the descriptor if it is still owned. Every failed
call throws `EnvironmentError` (`socket-setup`).

`bind_to_device(ifindex)` resolves the index to a name with `if_indextoname`
and sets `SO_BINDTODEVICE`. It is how the bootstrap round and the UDP backend
pin themselves to the local interface. It takes the index, not the
`NetworkInterface`, so that `net/` sits below `system/`. It refuses an index
of 0 or one that names no interface: an empty name would unbind the socket
silently. `unprivileged_bind_to_device()` reports whether the running kernel
lets a process without `CAP_NET_RAW` use the option (Linux 5.7 and later). It
tries once on a throwaway socket bound to `lo`; the tests read it to decide
what needs root.

The multicast setters wrap the `IPPROTO_IP` options. `join_multicast` and
`leave_multicast` name the group and the interface by index (`ip_mreqn`).
`set_multicast_interface` picks the interface the datagrams leave by.
`set_multicast_loop` says whether the members on this host get the socket's
own datagrams back. `set_multicast_ttl` bounds their hops; 1 keeps them on the
link. The UDP backend uses the four for its multicast group, and
`set_broadcast` for `broadcast`.

`set_receive_timeout` bounds how long a blocking receive waits before
`EAGAIN` (`SO_RCVTIMEO`). The bootstrap round uses it to act on silence:
without it an unanswered handshake would block forever, with it the loop wakes
and re-sends to whoever still owes an answer.

`set_receive_buffer` and `set_send_buffer` enlarge the kernel buffers, so a burst
queues while the single-threaded loop is busy instead of being dropped. They
try `SO_RCVBUFFORCE` / `SO_SNDBUFFORCE` first, which bypass
`net.core.rmem_max` / `net.core.wmem_max` and need `CAP_NET_ADMIN`, and fall
back to the capped `SO_RCVBUF` / `SO_SNDBUF`. The return value is the kernel's
readback, which is double the granted request; a value below `2 * bytes` means
the request was clamped.

`Socket` backs the socket of the bootstrap round (`discovery::run_round`,
which `discovery::discover` and `discovery::exchange` run), the UDP backend's
data socket and the io_uring example backend's.

The header also holds `net::socket_address(ip_address, port)`, an inline function
that builds the `sockaddr_in` of an IPv4 address and a port in network byte
order. `Socket::bind`, the UDP backend's `send_to` and the bootstrap round
build their addresses with it.

## Wire helpers

`include/net/wire.h` holds the big-endian scalar helpers of the wire, in
`net::wire`:

```cpp
template<std::unsigned_integral T>
constexpr void put(std::span<std::uint8_t> out, std::size_t offset, T value) noexcept;
template<std::unsigned_integral T>
constexpr T get(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept;
// put_u16 / put_u32 / put_u64 and get_u16 / get_u32 / get_u64: the same, by width
```

`put` writes `value` at `offset` of `out`, most significant byte first; `get`
reads it back. Both are constant expressions and check nothing: the caller
gives an offset that leaves room for the value. The discovery record reads
the id of a capability blob through `get_u32` (`src/system/record.cpp`). The
RDMA backend writes and reads its arena geometry through `put_u16` and
`get_u16`, the AF_XDP backend its queue mask through `put_u64` and `get_u64`.

## Cross-references

- Buffer types underneath `Packet`: [Memory & buffers](memory.md).
- Per-backend wire format (`HeadersTuple`): [Backend implementations](backends.md).
- The path of a frame from a `send` to a routine: [The path of a message](message-path.md).
- The bootstrap round that uses `Socket`: [Cluster & systems → Discovery](cluster.md#discovery-protocol).
- Address types in the glossary: [Reference → Glossary](../reference/glossary.md).
