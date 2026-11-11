# XDP code generation

!!! info "Source of truth"
    [`include/xdp/gen/code_builder.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/code_builder.h),
    [`include/xdp/gen/snippets.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/snippets.h),
    [`include/xdp/gen/function.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/function.h),
    [`include/xdp/gen/map.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/map.h),
    [`include/xdp/operations.h`](https://github.com/swystems/commpass/blob/main/include/xdp/operations.h),
    [`include/xdp/compiler.h`](https://github.com/swystems/commpass/blob/main/include/xdp/compiler.h),
    [`include/xdp/attach_mode.h`](https://github.com/swystems/commpass/blob/main/include/xdp/attach_mode.h),
    the three generators under `src/xdp/programs/subprogs/`, and the fixtures under `tests/unit/xdp/golden/`:
    the C the generators produce for one specification, pinned byte for byte.

Every kernel-side routine's body is produced as a BPF C string at run time, then compiled to an ELF object and
loaded into the kernel. The dispatcher and the AF_XDP redirect are not: they are C files,
`src/xdp/dispatcher.c` and `src/xdp/socket_redirect.c`, compiled at build time and embedded in the library.
The redirect's port is a word of its read-only data, set before the load. This page documents the pieces that
make the generation work. The architectural picture (the dispatcher and `freplace`) lives in
[XDP architecture](xdp.md).

## CodeBuilder

```cpp
class CodeBuilder {
 public:
  explicit CodeBuilder(std::string license = "GPL");

  CodeBuilder &add_function(Function &&function);
  CodeBuilder &add_map(Map &&map);
  const std::vector<Map> &maps() const noexcept;
  CodeBuilder &add_global_declaration(std::string &&declaration);
  CodeBuilder &add_include(std::string &&include);
  CodeBuilder &add_include(std::initializer_list<std::string> &&includes);

  std::string build() const noexcept;

  // the pieces the sub-programs share:
  CodeBuilder &filter_port(std::uint16_t port);
  CodeBuilder &setup_quorum(std::size_t cluster_size, std::size_t rounds, std::size_t min_quorum);
  CodeBuilder &setup_state(std::size_t state_size, int state_map_fd) noexcept;
};
```

A `CodeBuilder` accumulates BPF C source in four buckets, emitted in this order:

1. **Includes**, kept in a set sorted in descending alphabetical order. The constructor adds the default
   list: `bpf/bpf_helpers.h`, `linux/bpf.h`, `string.h`, `linux/if_ether.h`, `linux/ip.h`, `linux/in.h`,
   `linux/udp.h`, `bpf/bpf_endian.h`.
2. **Global declarations**, arbitrary C text, emitted before the maps so that a map's value type can be a
   declared struct. The order serves [`timeout_kernel`](../programming-model/kernel-actions.md#timeout_kernel),
   whose timer map has a value struct wrapping a `bpf_timer`. The constructor adds
   `#define COMMPASS_FRAME_HDR 8`, the frame header's size (`net::FrameHeader::size`), to every program.
3. **Maps**, `Map` structs emitted in the BTF-defined layout libbpf reads (`SEC(".maps")`).
4. **Functions**, `Function` structs in the order they were added.

`build()` concatenates the buckets and ends with `char _license[] SEC("license") = "GPL";` (the constructor's
`license`). The builder emits no entry function: the caller adds a `Function` with a section name to be the
program's entry. `Program(builder, entry)` adds one more global declaration before it compiles,
`#define RETURN_NOW (1u << 31)`: the bit a sub-program sets on a verdict that decides the packet at once.
`maps()` lists the maps added so far; `SubProgram` reads it to rewire every map with a `reuse_fd`.

## Function

```cpp
struct Function {
  std::optional<std::string> section{std::nullopt};     // SEC("…")
  std::optional<std::string> qualifiers{std::nullopt};  // e.g. "static inline"
  std::string return_type;
  std::string name;
  std::string parameters;  // raw, no parentheses
  std::string body;        // raw, no braces

  std::string to_string() const noexcept;
};
```

A plain aggregate. `to_string()` emits `SEC("…")` on its own line when `section` is set, then the qualifiers,
then `return_type name(parameters) {`, the body, and the closing brace. The three routines' entry function is
`int receive(struct xdp_md *ctx)` in the section `recv`. The section is one libbpf does not know on purpose: a
known one such as `xdp` sets an expected attach type, which the kernel refuses on an extension program.

## Map

```cpp
struct TypeInfo {
  std::string text;  // the C type as the generated program spells it
  std::size_t size;  // its size in bytes, what the kernel is told
  constexpr TypeInfo(std::string text, std::size_t size);
};

struct Map {
  std::string  name;
  bpf_map_type map_type{BPF_MAP_TYPE_ARRAY};
  uint32_t     flags{0};
  TypeInfo     key_type;
  TypeInfo     value_type;
  uint32_t     max_entries;
  bool         pin{false};
  std::string  pin_path{"/sys/fs/bpf/state"};
  int          reuse_fd{-1};

  std::string to_string() const noexcept;
};
```

`to_string()` emits the BTF-defined map declaration, the type and the flags as their numbers. The state map
of the golden fixtures, one mmapable entry of eight bytes:

```c
struct {
  __uint(type, 2);
  __uint(map_flags, 1024);
  __type(key, int);
  __type(value, __u8[8]);
  __uint(max_entries, 1);
  __uint(pinning, LIBBPF_PIN_NONE);
} state_map SEC(".maps");
```

The pinning line is `LIBBPF_PIN_BY_NAME` when `pin` is set. A `Map` with `pin` set is also pinned at
`pin_path` by `operations::create_map`, which names the path in its failure; `/sys/fs/bpf/state` is today's
one value. `reuse_fd` names an existing map the program is rewired to at load time, how user space and the
BPF program share one kernel map (see [Operations](#operations)).

## Standard snippets

[`include/xdp/gen/snippets.h`](https://github.com/swystems/commpass/blob/main/include/xdp/gen/snippets.h)
defines the building blocks the sub-programs share. Most are `constexpr` factories returning a `Function` or
a `Map`. `quorum_round_declaration` and `tag_check` return C text, and `member_endpoint_function` is built
from the peer list at run time. The header also fixes the offsets the C reads: `FRAME_TAG_OFFSET` (2) and
`FRAME_SENDER_OFFSET` (4) in the frame header, `QUORUM_ROUND_HEADER` (11) and `QUORUM_ROUND_ALIGNMENT` (8).

| Snippet                                                   | Returns            | What it produces                                                                        |
|-----------------------------------------------------------|--------------------|-----------------------------------------------------------------------------------------|
| `quorum_bitmap_bytes(position_count)`                     | `std::size_t`      | The bitmap bytes of a round: `ceil(position_count / 8)`, at least one.                  |
| `quorum_round_bytes(position_count)`                      | `std::size_t`      | The size of `struct quorum_round`: the eleven-byte header plus the bitmap, padded to eight. |
| `quorum_round_declaration(position_count)`                | `std::string`      | The C declaration of `struct quorum_round`.                                             |
| `quorum_map(position_count, rounds)`                      | `Map`              | `quorum_map`: `rounds` entries of `struct quorum_round`, mmapable.                      |
| `quorum_add_function(position_count, rounds, min_quorum)` | `Function`         | `__u8 quorum_add(__u32 position, __u64 key)`: one vote.                                 |
| `state_map(state_size, state_map_fd)`                     | `Map`              | `state_map`: one entry of `__u8[state_size]`, mmapable, rewired to `state_map_fd`.      |
| `addr_swap_function(self_position)`                       | `Function`         | `void swap_eth_ip_addr(void *data)`: a received frame turned into its echo.             |
| `is_commpass_frame()`                                     | `Function`         | `int is_commpass_frame(void *data_start, void *data_end)`: the frame filter.            |
| `member_endpoint_function(remotes)`                       | `Function`         | `int sender_is_member(__u32 position, __u32 saddr, __u16 sport)`: the membership gate.  |
| `tag_check(tag)`                                          | `std::string`      | The tag check: `return XDP_PASS` on a frame of another payload type.                    |
| `SENDER_POSITION`                                         | `std::string_view` | The C expression of the sender position the frame header names.                         |

**The round.** `quorum_round_declaration` emits the struct whose fields `quorum_add` and the handle read:

```c
struct quorum_round {
  __u64 key;
  __u8 open;
  __u8 done;
  __u8 tally;
  __u8 bits[1];
};
```

The bitmap holds one bit per cluster position (`bits[1]` for the fixtures' three positions). The key's
alignment pads the struct to a multiple of eight bytes, which is also the stride of the map's mmap: a mmapable
array stores its values at `round_up(value_size, 8)`. So the kernel's view of the rounds and the handle's
agree by construction.

**The rounds map.** `quorum_map` is `rounds` entries of `struct quorum_round`, `BPF_F_MMAPABLE`, read by the
`QuorumHandle`. Its value is sized from the positions (the bitmap, one bit per possible voter) and the map
from the registration's rounds, never from the quorum threshold.

**The vote.** `quorum_add(position, key)` records the vote of `position` in the round `key` names. Its entry
is `key % QUORUM_ROUNDS`. The function drops a position outside `[0, position_count)` before it touches the
bitmap. A missing entry returns 0 too, failing closed: a `-1` would come back as 255 in a `__u8` and pass any
threshold. A closed entry, or one holding a smaller key, is claimed by the new key and reset. A larger key in
the entry makes the vote late, and nothing is counted. A done round takes no vote, and so does a repeated
voter. A new voter's bit is set, the tally stepped, the round marked done at `min_quorum`, and the tally
returned; every other path returns 0. The caller fires when the returned tally equals the threshold, so the
body runs on the threshold exactly.

**The state map.** `state_map(state_size, state_map_fd)` is the one-entry `__u8[state_size]` array behind
[`Commpass::create_state`](../api.md#create_state), `BPF_F_MMAPABLE`, with `reuse_fd = state_map_fd`. The
kernel side and user space share the same bytes.

**The echo.** `swap_eth_ip_addr(data)` swaps the Ethernet addresses, swaps the IP addresses, swaps the UDP
ports (an echo between two ports goes back to the sender's), and zeroes the UDP checksum. The IP header's
checksum stays valid: swapping two fields does not change the one's-complement sum. It then writes
`self_position` into the [frame header](net.md#frame-header)'s sender field, at byte 4, so the echo names the
echoing node. `RETX` uses it; the receive and timeout generators always add the function, and clang drops it
when nothing calls it.

**The frame filter.** `is_commpass_frame(data_start, data_end)` bounds-checks the Ethernet, IPv4 and UDP
headers plus the eight-byte frame header. It then requires Ethernet type IPv4, IP protocol UDP, UDP
destination `COMMPASS_PORT`, and the frame header's magic (`0xC5`, spelled 197) and version (1). The XDP hook
sees every frame on the interface. Matching the port keeps a process's kernel-side routines to the frames
addressed to it, so co-hosted processes stay apart and a non-default `Options::port` is matched.
`CodeBuilder::filter_port(port)` defines `COMMPASS_PORT` and adds this function; every sub-program calls it
first. The payload starts `COMMPASS_FRAME_HDR` bytes after the UDP header.

**The membership gate.** `sender_is_member(position, saddr, sport)` has one `case` per discovered remote.
The frame's IPv4 source and UDP source port, as they sit in the packet, must be the endpoint the peer list
gives the position the header names. Self has no case, so this node's own frames never pass. A position the cluster
does not have falls to `default: return 0`. Every sub-program calls it after the tag check, the quorum before
`quorum_add`: another cluster's frame, a forged sender or an own frame passes to the stack and casts no vote.

**The tag check.** `tag_check(tag)` reads the header's third and fourth bytes in network order and returns
`XDP_PASS` when they are not the payload type's tag. A kernel-side routine thus sees the frames of its type
only. `SENDER_POSITION` reads the fifth and sixth bytes the same way; `xdp::Quorum` hands the value to
`quorum_add`, and every routine hands it to `sender_is_member`.

The entry function of the receive program, after the filter, the tag check and the gate, as the golden
fixture `receive.c` spells it for an eight-byte payload:

```c
__u32 packet_size = 8;
__u8 *packet = (__u8*)data_start + sizeof (struct ethhdr) + sizeof (struct iphdr) + sizeof (struct udphdr) + COMMPASS_FRAME_HDR;
if ((void*)(packet + packet_size) > data_end)
  return XDP_PASS;

int key = 0;
__u8 *state = bpf_map_lookup_elem(&state_map, &key);
if (!state)
  return XDP_PASS;

if (!((*(__s32 *) ((packet) + 0)) == 3)) {
  return XDP_PASS;
}

(*(__s32 *) ((packet) + 4)) = 100;
(*(__s32 *) ((state) + 0)) = (*(__s32 *) ((state) + 0)) + 1;


return XDP_PASS;
```

The condition and the updates are the [DSL](../programming-model/dsl.md)'s `to_string()`: a member pointer
becomes a fixed-offset read through `packet` or `state`, as `(*(__s32 *) ((packet) + 0))` here. The verdict
is `XDP_PASS` for `PASS`, `RETURN_NOW | XDP_DROP` for `DROP` and `RETURN_NOW | XDP_TX` for `RETX`. `PASS`
carries no `RETURN_NOW` on purpose: a frame still wanted in user space must reach the AF_XDP redirect, which
runs later in the chain. A frame of another port, type or sender, or one too short for the payload, returns
`XDP_PASS` before the condition.

`CodeBuilder::setup_quorum(cluster_size, rounds, min_quorum)` registers `#define QUORUM_ROUNDS <rounds>`, the
round struct's declaration, `quorum_map(cluster_size, rounds)` and
`quorum_add_function(cluster_size, rounds, min_quorum)` in one call. One value, `cluster_size` (the
positions, self included), feeds the bitmap and the bounds check, so they cannot drift apart.
`CodeBuilder::setup_state(state_size, fd)` registers `state_map(max(state_size, 1), fd)`. The descriptor is
the offloaded state's; a routine that reads no state passes `-1` and gets a one-byte map nobody reads, since
the kernel refuses a zero-byte value.

The timeout program adds `#define TIMEOUT_NS <ns>ULL`, the declaration
`struct timeout_val { struct bpf_timer timer; __u8 initialized; };` and the map `timeout_map`: one entry of
that struct, flags 0, which libbpf creates at load with BTF. Its expiry callback is
`static int timeout_expired(void *map, int *key, struct timeout_val *val)`: it looks the state up, runs the
expiry updates and re-arms the timer with `bpf_timer_start`. Its entry function runs the packet updates,
initialises the timer on the first packet (`bpf_timer_init`, `bpf_timer_set_callback`) and re-arms it. When
the kernel has syscall programs (`xdp::syscall_programs_supported()`, Linux 5.14), the program also carries
`SEC("syscall") int arm(void *ctx)`, which initialises and starts the timer the same way:

```c
SEC("syscall")
int arm(void *ctx) {

int key = 0;
struct timeout_val *tv = bpf_map_lookup_elem(&timeout_map, &key);
if (!tv)
  return 1;
if (!tv->initialized) {
  bpf_timer_init(&tv->timer, &timeout_map, 1 /* CLOCK_MONOTONIC */);
  bpf_timer_set_callback(&tv->timer, timeout_expired);
  tv->initialized = 1;
}
bpf_timer_start(&tv->timer, TIMEOUT_NS, 0);
return 0;
          
}
```

The registration runs it once through `bpf_prog_test_run_opts` (`Timeout::arm`), so the timer runs from
registration and a peer that never sends is suspected after one window. The timeout program also carries
`swap_eth_ip_addr` for its `RETX` echo, as the receive program does. Its generator is `arrival_function` for
the entry, `expiry_function` for the callback and `arm_function` for the syscall program. The arrival path has
seven named holes: `{tag_check}`, `{sender_position}`, `{packet_size}`, `{condition}`, `{updates}`, `{echo}`
and `{action}`.

!!! info "The bitmap is sized by the positions; the threshold never reaches the map"

    `setup_quorum` sizes the bitmap from the positions and the map from the rounds, never from `min_quorum`.
    A sender's bit is its position in `[0, cluster.size())`. The threshold only ends a round (`quorum_add`
    marks it done), and the sub-program body fires when the tally `quorum_add` returns equals it.

    A bitmap sized from the threshold would be too small for any cluster with more than
    `8 * ceil(min_quorum / 8)` positions (nine positions behind a threshold of two, say). The last position's bit would address
    a byte past the map value. That is not an out-of-bounds write at run time: the verifier refuses the
    program at load, and the whole kernel-side quorum fails to attach.

!!! info "A frame from outside the cluster cannot vote"

    `quorum_add` rejects `position >= position_count` before it touches the bitmap. A frame whose header names
    a position the cluster does not have sets no bit and returns a tally of 0. The bound is also what proves
    to the verifier that the bitmap index stays inside the value. Before it, `sender_is_member` checks that the
    frame came from the endpoint the list gives that position. A frame of another cluster, a forged sender or
    this node's own frame sets no bit either.

    The gate's default arm returns 0, not a position. A default that named a position would let any host
    reaching the data port cast that position's vote. Then `n - 1` real peers plus a stranger would reach a
    threshold of `n`.

## Compiler

```cpp
class Compiler {
 public:
  static std::vector<uint8_t> compile(const std::string &source);
  static std::vector<uint8_t> compile(const std::string &&source);
  static std::filesystem::path cache_dir();
  static uint64_t fingerprint(std::string_view text);  // FNV-1a, 64 bits
  static std::string_view compile_flags() noexcept;    // "-g -O2 -target bpf -c -x c"
  static uint64_t key_of(std::string_view source);     // the store's key: fingerprint(source + "\n" + compile_flags())
};
```

`compile` first looks the source up in the store. The key is `key_of(source)`, the object `<store>/<key>.o`
with the key in sixteen hex digits. An object that is there and opens with the ELF magic is returned at once,
so a hit needs no clang. An object that is not an ELF (a copy gone wrong) is not served: it is recompiled, or
named in the refusal below.

On a miss, `compile` writes the source to `<store>/<key>.<pid>.<n>.c` and runs clang on it as a child
process. The child is spawned with `posix_spawnp`, no shell, stdin from `/dev/null`, stderr captured; the read
and the wait are retried on `EINTR`. The command is `clang -g -O2 -target bpf -c -x c <source> -o <temporary object>`; the Debian and
Ubuntu multiarch directory is added with `-idirafter` when `gcc -print-multiarch` names one. A rejected
program throws `EnvironmentError` (`xdp-compile`). Its message quotes clang's status and diagnostics and ends
with `the generated program is kept at <path>`: the source moves to the store's `rejected/<key>.c`. It is
kept because a generated program names its fields by offset, and the line clang points at is readable only
with the text.
An accepted object is renamed to `<key>.o`. The rename is atomic, so a reader never sees a partial object and a
failed compile leaves nothing behind. Two compiles of one source (two threads, or two processes) end with one
object. The clang banner and the multiarch directory are noted beside it in `<key>.clang`, for the reader
of the store; nothing reads it. Warnings go to the log at DEBUG.

A clang that cannot be run is another matter. `posix_spawnp` fails with `ENOENT`, at the banner or at the
compile, and `compile` throws `ConfigError` (`compiler-missing`). The message names clang, the object's name
and the store, keeps the source under the store's `missing/<key>.c`, and gives the three ways out. Install
clang. Or compile the kept source elsewhere with the flags the message quotes and place the object under the
name it gives. The source carries this node's port, position and peers, so no other node's store serves it.
Or use the routine's user-space twin. The facade's `*_kernel` methods rethrow it naming the routine and its
twin: `receive_kernel` and `receive`, `receive_kernel with RETX (ack_kernel)` and `receive with RETX (ack)`,
`quorum_kernel` and `quorum`, `timeout_kernel` and `timeout`. So clang is optional at run time. A node without
it runs `init`, every backend (the dispatcher and the AF_XDP redirect are embedded, built with the library)
and every user-space routine.

The store's key is an FNV-1a fingerprint of the source and the compile flags (`key_of`, `compile_flags`), not
of the compiler's version. A clang upgrade keeps the store, since the object is the same program as the
verifier sees it. A snippet change changes the source and a flag change changes the key, so a stale object
never serves a changed routine. The generated source carries the instance's port, its position and its peers'
addresses, so the store serves the node that made it. The store is `COMMPASS_XDP_CACHE` when set, else
`$XDG_CACHE_HOME/commpass/xdp`, else `~/.cache/commpass/xdp` (root's home for a program run as root), else
`commpass-xdp` under the temporary directory.

The object is handed to libbpf (`bpf_object__open_mem`) by the caller, `Program::compile` in
[`include/xdp/programs/program.h`](https://github.com/swystems/commpass/blob/main/include/xdp/programs/program.h),
which then finds the entry by name.

## Operations

[`include/xdp/operations.h`](https://github.com/swystems/commpass/blob/main/include/xdp/operations.h)
holds the two libbpf calls the loaders need:

```cpp
namespace commpass::xdp::operations {
  int  create_map(const gen::Map &map);                     // bpf_map_create, then bpf_obj_pin when map.pin
  void reuse_map(struct bpf_object *obj,
                 const std::string &map_name, int fd);      // bpf_map__reuse_fd
}
```

`create_map` creates a `gen::Map` in the kernel from its description (the type, the key and value sizes, the
entries, the flags) and pins it at `pin_path` when `pin` is set. `xdp::StateMap::create` goes through it.
`reuse_map` points the map named `map_name` of an opened, not yet loaded `bpf_object` at the existing map
`fd`. That is how the user-space `state_map` ends up shared by every sub-program and the user-space `mmap`.
Both throw `EnvironmentError` (`xdp-setup`) when the kernel or libbpf refuses.

## Mode discovery

```cpp
enum class AttachMode : std::uint32_t { SKB = XDP_FLAGS_SKB_MODE, DRV = XDP_FLAGS_DRV_MODE, HW = XDP_FLAGS_HW_MODE };
inline constexpr std::array<AttachMode, 3> ATTACH_MODES_BEST_FIRST{AttachMode::HW, AttachMode::DRV, AttachMode::SKB};
inline constexpr int BUSY_ATTEMPTS = 40;
inline constexpr std::chrono::milliseconds BUSY_PAUSE{25};

system::XdpSupport probe_support(int ifindex, bool fresh = false);
std::string busy_interface_message(int ifindex, unsigned holder);
void record_attached(int ifindex, system::XdpSupport mode);
void forget_attached(int ifindex);
std::size_t probe_attempts(int ifindex) noexcept;
bool may_attach() noexcept;
bool syscall_programs_supported() noexcept;
std::span<const std::uint8_t> probe_program() noexcept;
```

[`include/xdp/attach_mode.h`](https://github.com/swystems/commpass/blob/main/include/xdp/attach_mode.h)
declares the probe. The program it attaches is `src/xdp/probe.c`: `xdp_main`, whose body is
`return XDP_PASS`, two BPF instructions once compiled. It is compiled at build time by clang's BPF target and
embedded as `PROBE_ELF` through `cmake/embed_bytes.cmake`; `xdp::probe_program()` exposes the bytes. One pass
tries each mode, best first. For a mode it opens the object, finds `xdp_main`, loads the program (with the
interface's index set on it for HW), attaches it with `bpf_xdp_attach` and detaches it. The first mode that takes the
program is the result. A load refused with
`EPERM` in SKB mode, or an attach refused with `EPERM`, is `EnvironmentError` (`xdp-attach`): the process
lacks the privilege. When no mode takes it, the result is `NONE`.

The result is a `system::XdpSupport` (the record's type, `include/system/nic/xdp_support.h`), whose values
the header asserts to be the kernel's attach flags. The facade probes once per interface per process, and
only when a decision needs it: the AF_XDP candidacy at init, the dispatcher, a kernel-side routine. The result
is cached per interface; `fresh` probes again; a failure is not cached; `probe_attempts(ifindex)` counts the
real probes. The value feeds the `Dispatcher` constructor through `NetworkInterface::xdp_support()`.

A busy interface (an attach refused with `EBUSY` or `EEXIST`) is retried: `BUSY_ATTEMPTS` passes,
`BUSY_PAUSE` apart, one second in all. Two processes starting on one host probe the same interface at the
same instant, and each holds its probe program for microseconds. Between passes the probe asks whether this
process's own dispatcher holds the interface and, if so, returns its mode at once. `record_attached` says so
after the dispatcher's link is attached, `forget_attached` before it goes. A program that stays for the whole
window makes the probe throw `EnvironmentError` (`xdp-attach`) with `busy_interface_message`: the program's id
(queried with `bpf_xdp_query_id`), the interface's name and the window. A busy interface is never read as no
support. The dispatcher's attach waits the same window before it refuses the same way.

`may_attach()` reads the effective capability set from `/proc/self/status`: `CAP_NET_ADMIN` and either
`CAP_BPF` or `CAP_SYS_ADMIN`, which root has. The facade asks it before probing for an automatic backend
choice, so a user without the privilege runs over UDP or RDMA instead of failing at init.
`syscall_programs_supported()` asks libbpf once per process whether the kernel loads `BPF_PROG_TYPE_SYSCALL`
programs, what arms a `timeout_kernel`'s timer at registration.

## End-to-end (kernel-side routine registration)

For [`Commpass::receive_kernel<P>(condition, updates)`](../api.md#receive_kernel):

1. The seam. The facade claims the tag of `P` in the routine table, binds the one state the routine names,
   builds a `backends::RoutineSpec` and calls `offload_plane()->install(spec)`. On UDP, on AF_XDP and on a
   single node that is `backends::XdpOffload::install`, which emplaces the sub-program (step 3). The
   binding of a state creates its map on the first routine that names the type and maps the memory onto it,
   at the same address.
2. `xdp::Dispatcher` is already loaded, one per interface per process and shared by the instances that need
   it (`Commpass::xdp_dispatcher()`, attached on its first call). It is the embedded program with its
   `MAX_PROGRAMS = 16` stub slots and its `used` word, zero while no slot is taken.
3. `dispatcher.emplace_program<xdp::Receive>(state_fd, remotes, tag, sizeof(P), state_size, condition, updates, action, self_position, local_port)`.
   The arguments: the map descriptor of the state, the remotes of the cluster for the membership gate, this
   node's position for the echo, this process's port for the filter.
    - `SubProgram::checked(condition, updates, tag, sizeof(P), state_size)` validates every member the DSL
      names against the payload type and the state (`ConfigError`, `dsl-field`) before any code is
      generated.
    - `xdp::Receive::generate_code(...)` constructs a `CodeBuilder` (which declares `COMMPASS_FRAME_HDR`),
      calls `filter_port(local_port)` and `setup_state(state_size, state_fd)`, adds `sender_is_member` over
      the remotes and `swap_eth_ip_addr` with this node's position, and finally the entry function
      `receive`. Its body pastes the `meta::Condition` and `meta::Updates`
      [DSL](../programming-model/dsl.md) texts and returns the verdict of `action`.
    - `Program(builder, "receive")` adds the `RETURN_NOW` declaration, calls `Compiler::compile(builder.build())`
      and opens the object with libbpf, finding `receive` by name. `SubProgram`'s constructor then rewires
      `state_map` to `state_fd` through `operations::reuse_map`.
    - The dispatcher takes the lowest free slot and calls
      `attach_to_dispatcher(dispatcher_fd, "program_<slot>")`. The program's type becomes
      `BPF_PROG_TYPE_EXT` and its attach target the slot function; the object is loaded, and
      `bpf_program__attach_freplace` plugs it into the slot.
4. The dispatcher sets the slot's `used` bit after the link is up. The facade returns the `OffloadHandle`:
   the slot and its generation.
5. From this moment on, every packet the interface receives runs the dispatcher, which calls the new
   sub-program. A matching frame runs the condition and the updates inside the kernel before the dispatcher
   returns.

A quorum goes through `install_quorum` and comes back as an `xdp::QuorumHandle`; a timeout goes through
`install`, and the offload arms its timer (`Timeout::arm`) where the kernel runs syscall programs. A removal
(`OffloadHandle::remove`, `QuorumHandle::remove`) is checked against the slot's generation
(`stale-offload-handle`, `stale-quorum-handle`) and then `Dispatcher::remove(slot)`.

## Cross-references

- Architectural picture (the dispatcher, the sub-programs, `freplace`): [XDP architecture](xdp.md).
- The DSL that drives the `Receive`, `Quorum` and `Timeout` bodies:
  [Programming model: DSL](../programming-model/dsl.md).
- State sharing via `state_map`: [Programming model: Shared state](../programming-model/state.md).
- The kernel-side routines as a program sees them:
  [Programming model: Kernel-side routines](../programming-model/kernel-actions.md).
- Per-NIC XDP mode discovery feeds into:
  [Cluster and systems: NetworkInterface](cluster.md#networkinterface).
- The kernel-side path of a frame, step by step: [The path of a message](message-path.md).
