# Memory and buffers

!!! info "Source of truth"
    [`include/mem/`](https://github.com/swystems/commpass/tree/main/include/mem)
    (`buffer.h`, `arena_geometry.h`, `buffered_arena.h`, `state_memory.h`, `buffer/owned_buffer.h`,
    `buffer/view_buffer.h`, `buffer/fixed_buffer.h`,
    `buffer/base_buffer.h`). Update this page when those headers change.

## Memory-management principles

The library follows the standard C++ guidelines:

- **RAII**: resources are acquired in constructors and released in destructors.
- **Single owner**: every resource has one owner that controls its lifetime.
  Smart pointers express this.
- **No `new` or `delete`** outside placement-new in the few well-defined
  places; [`Commpass::create_state`](../programming-model/state.md) is the
  obvious one.
- **No raw owning pointers**: references for non-owning access,
  `std::unique_ptr` and `std::shared_ptr` for ownership.

These rules hold except where a kernel API forces otherwise: an eBPF map's
file descriptor needs an explicit `close`.

## Buffer types

A buffer is a contiguous byte region. Three concrete types live under
`commpass::mem`:

| Class            | Owns memory? | Allocation                               | Best for                                                      |
|------------------|:------------:|------------------------------------------|---------------------------------------------------------------|
| `OwnedBuffer`    | yes          | heap (`std::unique_ptr`)                 | Long-lived buffers; a copy is `OwnedBuffer::copy(other)`.      |
| `ViewBuffer`     | no           | none                                     | A pointer and a length, like a `std::span` with extras.        |
| `FixedBuffer<N>` | yes          | inside the object (a C array of N bytes) | A compile-time size; a scratch buffer on the stack or in a member. |

All three derive from `BaseBuffer<uint8_t>` and satisfy the `Buffer` concept
defined in
[`include/mem/buffer.h`](https://github.com/swystems/commpass/blob/main/include/mem/buffer.h):

```cpp
template<typename T>
concept Buffer = requires(T buffer, std::size_t offset) {
  typename T::value_type;
  typename T::pointer;
  typename T::const_pointer;
  { buffer.data() } -> std::convertible_to<typename T::pointer>;
  { buffer.data() } -> std::convertible_to<typename T::const_pointer>;
  { buffer.size() } -> std::convertible_to<std::size_t>;
};
```

The static assertions in the same file lock in that all three types model
the concept.

## Iteration

`begin()` and `end()` are raw pointers: `BaseBuffer<uint8_t>::iterator` is
`uint8_t *`. A pointer is a contiguous iterator, which `buffer.h` asserts.

## Slices and splits

`ViewBuffer::slice(offset, length)` is a view of part of a view. A range
past the end of the view is refused with a `LogicError` (`out-of-range`).
The message names the range and the view's size. `split(n)` cuts a view into
`n` equal parts; `split(0)` is refused as `bad-argument`.

## BufferedArena

[`include/mem/buffered_arena.h`](https://github.com/swystems/commpass/blob/main/include/mem/buffered_arena.h)
defines `BufferedArena`: one large contiguous block sub-divided into a fixed
number of slots, in three areas.

```text
┌──────── BufferedArena ────────┐
│ ┌────────────┐ ┌────────────┐ │
│ │  receive   │ │   send     │ │
│ │  buffers   │ │  buffers   │ │
│ └────────────┘ └────────────┘ │
│ ┌──────────────────────────┐  │
│ │ landing (one-sided RDMA) │  │
│ │ slots                    │  │
│ └──────────────────────────┘  │
└───────────────────────────────┘
```

### The geometry

The arena is allocated once, as a page-aligned `OwnedBuffer`, from a
**geometry**. The geometry is `mem::ArenaGeometry` in
`include/mem/arena_geometry.h`: the slot's bytes and the three pools' sizes.
`Options::arena` holds it on the facade, and every backend reads the one
value. No allocation happens on the hot path.

Inside each area the storage is cut into `ViewBuffer` slots of `slot_bytes`
usable bytes on a stride of `stride_of(slot_bytes)`, the cache-line
multiple above the slot. Every slot then starts on a cache line, and a
payload at an eight-byte offset is aligned for an eight-byte type. The bytes
between a slot's end and the next slot are padding nobody reads or sends.

The geometry's defaults are the constants of the class: `BUFFER_SIZE` 1500
on a `SLOT_STRIDE` of 1536, and the pools `RECEIVE_BUFFERS`, `SEND_BUFFERS`,
`LANDING_BUFFERS` (4096, 2048, 16). A program that sets nothing reads
nothing new. On RDMA the receive area's top half is the hardware multicast
group's ring and the bottom half the unicast queues'.

`BufferedArena(geometry)` takes any geometry: a 4096-byte slot lays its
slots on a 4096-byte stride. `BufferedArena(recv, send, landing)` takes any
three sizes of 1500-byte slots, zero included. A UDP instance needs no
landing slots. `geometry()`, `slot_bytes()`, `stride()` and the three pool
sizes read it back.

The backends check the slot against their own limits. UDP and AF_XDP throw
`ConfigError` (`slot-exceeds-mtu`) for a slot above the interface's MTU,
because a frame cannot exceed it. AF_XDP also refuses a slot above its UMEM frame of
4096 bytes (`invalid-option`). RDMA takes any slot on its unicast, since the
adapter segments at the path MTU. It carries the geometry in its discovery
record, because a peer's landing address is `base + slot × stride` on every
node. A peer whose geometry differs is refused, field by field
(`peer-record`; see [Backend implementations → RDMA](backends.md#rdma)).

### The three areas

In `BufferType` order:

- `RECEIVE`: the slots received frames are read into and, on RDMA, posted as
  receives.
- `SEND`: the slots frames are built in and sent from.
- `LANDING`: the slots a peer's one-sided write lands in and a one-sided
  read's data arrives in. They are the
  [landing rings](../reference/glossary.md) of the registers' one-sided
  plane.

Each `ArenaArea` records the index of its first slot. `find_buffer` decodes
a slot by its byte offset and by the area whose index range holds it. The
pools need not be equal. A buffer outside the arena, or off a slot boundary,
throws `LogicError` (`foreign-buffer`): the ownership rule.

`area_bytes(type)` is the contiguous bytes of one area. The RDMA backend
registers them as its memory regions, as [Backends → RDMA](backends.md#rdma)
describes. The receive and send areas are one region with local access
only; the landing area is its own, remotely writable region.

### The free list

The slot bookkeeping is a free list. Each area keeps a doubly linked list of
its free slots through two index arrays (`next`, `prev`) and a bit per slot
for the state check. `acquire(index)` unlinks any free index; the receive
paths re-acquire a specific slot. `release(index)` pushes the slot to the
head. `first_available()` is the head, and `free_count` is the list's length.
Every operation is O(1). A released slot is handed out again first,
cache-warm.

A frame a routine took (`net::Frame::take`) keeps its receive slot acquired
until its `net::Held` dies. Meanwhile the UDP backend, and the io_uring
example, arm a fresh slot in its place; with every slot of the pool held the
re-arm throws `ConfigError` (`capacity`). On RDMA the slot's receive is re-posted only
when the `Held` dies, so the posted receives are fewer by the held slots
meanwhile. On AF_XDP, whose frames are the UMEM's, a replacement frame goes
to the fill ring.

`acquire` twice or `release` twice throw `LogicError` (`slot-state`); an
index past the area throws `LogicError` (`out-of-range`); an empty list
throws `ConfigError` (`capacity`). The arena, like the UMEM pool and the
landing ring, belongs to one thread: the loop's.

## StateMemory

`mem::StateMemory` (`state_memory.h`) is the memory behind one application
state; [Shared state](../programming-model/state.md) is the programming
model's page. At creation it is `sizeof(T)` bytes of zeroed, page-aligned
private memory (`mmap(MAP_PRIVATE | MAP_ANONYMOUS)`, the size rounded up to
the page). After the offload it is the pages of the state's BPF map.
`remap_onto(fd)` copies the bytes out, maps the map over the same address
with `mmap(MAP_SHARED | MAP_FIXED)`, and copies the bytes back in. A refused
mapping leaves the private pages and the object intact and throws
`EnvironmentError` (`xdp-setup`).

The object is neither copyable nor movable, because the handles
`create_state` returned alias its address. The instance and every handle
share it through a `std::shared_ptr`; the last owner runs the state's
destructor, which `create_state` armed, and unmaps. A failed anonymous
mapping is `EnvironmentError` (`allocation`).

## Where each type is used

- **The RDMA backend** registers the arena as two memory regions (the
  receive and send areas with local access, the landing area with remote
  access). Each `ViewBuffer` in the arena is the target of an individual
  `ibv_post_send` or `ibv_post_recv`.
- **The UDP backend** uses the arena to recycle packet buffers between
  syscalls.
- **The AF_XDP backend** uses the kernel-managed UMEM directly, apart from
  `BufferedArena`.
- **`net::Frame<>`** wraps a `ViewBuffer` into the backend's memory. It is
  what `Backend::poll` hands a `FrameSink` and what a routine's typed payload
  references. It is valid until the routine (or the sink) returns, unless the
  routine takes it. With `frame.take()` the slot is the `net::Held`'s until
  it dies; see [Network types → Frame](net.md#frame). A program that wants the
  bytes without holding the slot copies them; `Frame<mem::OwnedBuffer>`
  exists for that, built from `mem::OwnedBuffer::copy`. The library itself
  never copies a received frame; see
  [`include/backends/backend.h`](https://github.com/swystems/commpass/blob/main/include/backends/backend.h).
