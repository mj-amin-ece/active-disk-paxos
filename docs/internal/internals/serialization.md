# Serialization

!!! info "Source of truth"
    [`include/utils/serializable.h`](https://github.com/swystems/commpass/blob/main/include/utils/serializable.h),
    [`include/system/record.h`](https://github.com/swystems/commpass/blob/main/include/system/record.h)
    (`DiscoveryRecord`, `CapabilityHook`),
    [`include/net/address/rdma_address.h`](https://github.com/swystems/commpass/blob/main/include/net/address/rdma_address.h)
    (`RdmaPort`), the RDMA entry's hooks in
    [`src/backends/rdma/backend.cpp`](https://github.com/swystems/commpass/blob/main/src/backends/rdma/backend.cpp),
    [`include/net/oob_header.h`](https://github.com/swystems/commpass/blob/main/include/net/oob_header.h)
    (`OobHeader`, `OOB_VERSION`).

commpass needs a small binary protocol without dependencies for the
discovery handshake and for `discovery::exchange`, the swap of queue pair
numbers and keys between RDMA peers. `utils::BinarySerializable` provides it.
The wire is in network byte order, every buffer is a `std::span`, and the
sizes are part of the types.

## The contract

```cpp
template<typename T>
concept Serializable = requires(const T value, std::span<uint8_t, T::serialized_size> out) {
  { value.serialize(out) };
};

template<std::size_t N>
class BinarySerializable {
 public:
  static constexpr std::size_t serialized_size = N;
  // protected: BinaryBuilder, BinaryParser   (see below)
};
```

A serialisable type carries its `serialized_size` as a `static constexpr`
and writes itself into a span of exactly that many bytes. `Serializable<T>`
is the concept that says so, and `BinarySerializable<N>` the base that gives
a type its size and the two helpers. Nothing is virtual: a wire type is a
value type. Reading back is the type's own static `deserialize(span)` or a
constructor from a span; the library requires no one shape.

Two types use the helpers. The discovery record is written and read through
the builder and the parser by one adapter in `src/system/record.cpp`, and
the RDMA port in `src/net/address/rdma_address.cpp`. `System` and
`NetworkInterface` do not serialise themselves.

With the size in the type, a buffer is sized at compile time and a span can
never be the wrong length.

## BinaryBuilder

`BinarySerializable<N>::BinaryBuilder` is what a `serialize()` uses to
append its fields:

```cpp
explicit BinaryBuilder(std::span<uint8_t, N> &output);

template<typename T>             // a range of scalars (an address's bytes, a blob)
  requires (std::ranges::range<T> && std::is_scalar_v<…>)
BinaryBuilder &add(const T &field);

template<typename T>             // one scalar
  requires std::is_scalar_v<T>
BinaryBuilder &add(const T &field);
```

The scalar `add` reverses the byte order on a little-endian host, so the
wire format is network byte order whatever the host. The range `add` appends
element by element. A field that would run past the N bytes throws
`LogicError` (`out-of-range`).

## BinaryParser

The mirror image:

```cpp
explicit BinaryParser(const std::span<uint8_t, N> &input);

template<typename T>             // one scalar, from network byte order
  requires (std::is_trivially_copyable_v<T> && !std::ranges::range<T> && std::is_scalar_v<T>)
T get();

template<typename T>             // a range whose size its type knows (an std::array)
  requires std::ranges::sized_range<T>
T get();

template<typename T, std::size_t Size>   // a nested value built from its span: get<MacAddress, MacAddress::size>()
T get();

template<std::size_t Size>       // the next Size bytes, for a nested type's own deserialize
std::span<uint8_t, Size> get_span();
```

A read that would run past the N bytes throws `LogicError` (`out-of-range`).

## The layouts on the wire

### `RdmaPort`

Twenty bytes: `sizeof(uint8_t) + sizeof(LidAddress) + 1 + GidAddress::size`.

```text
[port_index:1][lid:2][has_default_gid:1][default_gid:16]
```

The RDMA capability blob below carries it. `RdmaPort` also holds a
`gid_index`, the default GID's index in the hardware table (see
[GID selection](nic.md#default-gid-selection)). That index is local: each
node picks its own source GID, so it stays off the wire and the format above
is unchanged.

### `DiscoveryRecord`

`include/system/record.h`. The record is 85 bytes, fixed: `COMMON_SIZE` (21)
plus `BLOB_AREA` (64). Its scalars are big-endian.

| Offset | Bytes | Field         | Value                                                                                  |
|--------|-------|---------------|----------------------------------------------------------------------------------------|
| 0      | 1     | `version`     | `OOB_VERSION`; another version is refused at `read` (`ConfigError`, `peer-record`).     |
| 1      | 1     | `role`        | `system::Role` (0 MEMBER, 1 CLIENT); a byte naming no enumerator is clamped to MEMBER.   |
| 2      | 2     | `port`        | the process's UDP port; 0 is clamped to `constants::DEFAULT_PORT`.                       |
| 4      | 2     | `position`    | the [position](cluster.md#positions-the-one-per-remote-key) the sender computed for itself from its peer list. |
| 6      | 6     | `mac`         | `MacAddress`.                                                                           |
| 12     | 4     | `ip`          | the interface's default IP; the rest of the IP list stays local.                        |
| 16     | 4     | `xdp_support` | `system::XdpSupport` (`uint32_t`, the kernel's attach-flag values).                     |
| 20     | 1     | `backends`    | bit 0 the XDP hooks, bit 1 AF_XDP (the two `System` flags); the other bits are zero. A kind's support is its probe over the record, not a bit here. |
| 21     | 64    | blob area     | `[count]`, then `[id(4)][length(1)][bytes]` per capability blob; the id is the kind's 32-bit name hash (`backends::Kind::id`). A blob past the area is refused at the writer. |

There is no interface index: it is meaningful on the sender's host only, so
a remote's `ifindex()` is 0.

The capability blobs are each backend's to write and read. A registry
`Entry` may carry `capabilities(const LocalSystem &, const BackendOptions &)`
and `parse_capabilities(RemoteSystem &, span)`.
`Registry::capability_hooks(options)` hands them out as one `CapabilityHook`
per entry, each closing over the options the backend will be built with.
`DiscoveryRecord::of` takes the hooks to build the local node's record.
`DiscoveryRecord::to_remote` takes them to build the `RemoteSystem`, and
applies every blob through the hook of its backend's kind. A blob of a
backend no hook here reads is skipped with a debug log. UDP has no blob.

The AF_XDP blob is 9 bytes: a flag byte (bit 0: the NIC steers the port to
the set's one queue) and the 64-bit queue mask, big-endian. It is the queue
set the instance would bind, resolved from the request as the backend
resolves it (`RemoteSystem::afxdp_queues()`; the local node keeps its own as
the record is built). The two-instance rule reads it on every node.

The RDMA blob is 30 bytes. It starts with the default port's image, the
`RdmaPort` format above (20 bytes). Then one byte for the one-sided atomic
capability, and one for whether the port is an active Ethernet (RoCE) port
(`NetworkInterface::is_ethernet_active`, what the multicast decision reads).
Then the arena geometry as four big-endian 16-bit numbers: `slot_bytes`,
`receive_slots`, `send_slots`, `landing_slots`.
The RDMA backend checks its own geometry against
`RemoteSystem::arena_geometry()` before any queue pair is built; a number
above 65535 is refused at the writer (`invalid-option`). A remote advertises
atomics only inside an RDMA blob, so `is_rdma_atomic_supported()` implies
`is_rdma_supported()` by construction.

The record on the wire is what `discovery::discover` sends and reads. The
cluster keeps the local one (`Cluster::local_record`), so an exchange round
answers a late hello with the same bytes, blobs included. After the port
check, the receiver cross-checks the record's `position` against the one its
own list gives the sender's endpoint. A mismatch throws `ConfigError`
(`peer-list-mismatch`): two nodes given different peer lists stop at
discovery instead of running with disagreeing tables.

The layout is pinned by `tests/unit/discovery/record_test.cpp`. Every other
test that needs a `RemoteSystem` without a NIC builds its record through
`tests/support/peers.h` (`test_support::record_of`, `make_remote`), so a
layout change breaks the pin and nothing else.

The record reached this shape over the versions of the bootstrap format
(`OOB_VERSION`). Version 2 added the RDMA atomic-capability byte, version 3
the role byte and version 4 the 2-byte UDP port. Version 5 made the record a
`DiscoveryRecord` with per-backend blobs and the sender's own position, and
put the eight-byte `net::FrameHeader` on every data frame. Version 6 gave
each blob its backend kind's 32-bit id behind a count. Version 7 grew the
blob area to 64 bytes, which makes the record 85 bytes.

## The out-of-band header

Both bootstrap UDP paths, discovery and `discovery::exchange`, prepend a
fixed 8-byte
[`OobHeader`](https://github.com/swystems/commpass/blob/main/include/net/oob_header.h)
to every datagram:

| Offset | Bytes | Field   | Value                                                                            |
|--------|-------|---------|----------------------------------------------------------------------------------|
| 0      | 4     | magic   | `0x434F4D50` ("COMP"). Also a sentinel for a peer of the other endianness.         |
| 4      | 2     | version | `OOB_VERSION`, 7 today. Bumped on every incompatible change to the bootstrap wire format, the record's size included. |
| 6      | 1     | phase   | `OobPhase::DISCOVERY` (0) or `OobPhase::EXCHANGE` (1).                            |
| 7      | 1     | flag    | `0` an initial datagram; `1` the reply to a peer's initial.                       |

!!! warning "Bump `OOB_VERSION` when the record changes"
    The header's version check and the record's own version byte are the
    two that run early enough to catch a layout change. A receiver reads
    into a buffer sized by its own constants and checks the real length
    (`MSG_TRUNC`) against the size it expects from that peer. A datagram of
    another size is dropped, and a record of another version is refused by
    `DiscoveryRecord::read`. Bumping `OOB_VERSION` keeps an older binary from
    accepting a newer header at all. `tests/unit/discovery/record_test.cpp`
    pins the record's layout and `tests/unit/utils/serialization_test.cpp`
    the builder's byte order.

At receive time the round checks the magic, the version, the phase, and that
the flag is one of `{0, 1}`. A mismatch is dropped in silence. It is a stray
packet from a foreign source on the same port, a leftover of a previous run,
or a datagram of the other phase. The phase byte lets future protocol
additions share the port without a new constant. The header is sent in
native byte order, for clusters of one architecture. A peer of the other
endianness reads a different magic and drops the datagram, which surfaces
the mismatch instead of corrupting state.

- **The discovery handshake** (`discovery::discover` in
  [`src/commpass.cpp`](https://github.com/swystems/commpass/blob/main/src/commpass.cpp)).
  Each node writes its `DiscoveryRecord` behind a header with
  `phase = DISCOVERY`. It sends the datagram to every peer on the port its
  list entry names (`ip[:port]`, default `DEFAULT_PORT` = 13254), from a
  socket bound to its own `Options::port`. The receiver also checks three
  things before `DiscoveryRecord::read`. The datagram is exactly
  `OOB_HEADER_SIZE + DiscoveryRecord::SIZE` bytes; the record's `port` and
  `ip` equal the datagram's source endpoint; its `position` is the one the
  local list gives that endpoint. See
  [Cluster and systems → Discovery](cluster.md#discovery-protocol).
- **`discovery::exchange`**, for a backend's setup. Each call exchanges a
  `ViewBuffer` of bytes with every peer at that peer's advertised port. The
  socket is bound to this process's `Options::port`: the same identity port
  discovery used and released. The two phases share the port and are told
  apart by the header's phase byte alone. A fixed second port would be one
  port per host, and two co-hosted processes would collide on it. The RDMA
  rounds are told apart by their payload sizes. The UD round carries a 4-byte
  queue pair number, and the READ round 20 bytes. The UC handshake is 16
  bytes: the queue pair number, the remote key and the landing area's base.
  After
  the header check, the receiver resolves the sender against the cluster by
  its `(ip, source port)` pair and drops an unknown one. It then checks that
  the payload's size is the one expected from that peer, so a header-only or
  short datagram never reaches the caller. The RDMA handshakes are not routed
  through `BinaryBuilder`. They are packed structs copied in native byte
  order, which is right on a cluster of one endianness; a mixed one would
  need per-field serialisation.

## Endianness

The builder and the parser read the host's byte order at compile time
(`std::endian::native`) and handle little-endian and big-endian hosts. A
mixed-endian host is not handled, and none modern enough matters. On a
little-endian host `add` and `get` copy the bytes in reverse; on a big-endian
host they copy straight through.

A custom `Serializable` type should use `BinaryBuilder::add` for its scalars
rather than `memcpy`: the builder is the one thing that guarantees network
byte order across hosts.

## Cross-references

- The discovery loop: [Cluster and systems → Discovery protocol](cluster.md#discovery-protocol).
- The RDMA per-context exchange: [Backend implementations → RDMA](backends.md#rdma).
- `RdmaPort` and `NetworkInterface` signatures: [Network types](net.md).
