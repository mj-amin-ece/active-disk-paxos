# Shared state

!!! info "Source of truth"
    [`include/meta/state.h`](https://github.com/swystems/commpass/blob/main/include/meta/state.h)
    (the base class and the concept).
    [`include/commpass.h`](https://github.com/swystems/commpass/blob/main/include/commpass.h)
    (`Commpass::create_state`; the offload in the kernel-side registrations of
    `src/commpass.cpp`).
    [`include/mem/state_memory.h`](https://github.com/swystems/commpass/blob/main/include/mem/state_memory.h)
    (the memory behind a state).
    [`include/xdp/state_map.h`](https://github.com/swystems/commpass/blob/main/include/xdp/state_map.h)
    (the eBPF map of an offloaded state).

[Kernel-side routines](kernel-actions.md) run in the kernel and cannot reach
user-space variables. To carry state across their invocations, and between
the kernel and user space, commpass offers a small shared-state abstraction.
A state is a plain object owned by the instance. The first kernel-side
routine that reads it moves it into an eBPF map that is `mmap`ed into both
worlds. A program without kernel-side routines pays nothing for its state:
no map, no `CAP_BPF`.

## Define a state type

```cpp
namespace commpass {
  class State { public: State() = default; };
  static_assert(std::is_standard_layout_v<State>);

  template<typename SubState>
  constexpr bool is_state_v =
      std::is_base_of_v<State, SubState>
      && std::is_standard_layout_v<SubState>;
}
```

Your type must:

1. Inherit from `commpass::State`.
2. Have standard layout. The `static_assert` enforces it for the base, and
   the `is_state_v` concept for your type.

```cpp
struct SharedState : commpass::State {
  int  marker{};
  int  untouched{};
  // standard layout: one access control, no virtual functions, no base-class data
};
```

!!! warning "Why standard layout"
    The same memory is read as `SharedState` on the user-space side and as a raw
    `__u8` array on the kernel side: the [DSL](dsl.md) emits accesses by byte
    offset. Only standard-layout types have a stable, well-defined layout
    under that aliasing.

## Allocate it: one per type

```cpp
template<typename T, typename... Args>
  requires is_state_v<T>
std::shared_ptr<T> create_state(Args &&...args);
```

```cpp
auto instance = Commpass::init(/* ... */);
auto state    = instance.create_state<SharedState>();     // {marker=0, untouched=0}
auto flags    = instance.create_state<MyFlags>(true);     // another type: fine
```

`create_state<T>`:

1. Maps `sizeof(T)` bytes of zeroed, page-aligned private memory
   (`mem::StateMemory`; the size is rounded up to the page, because a BPF
   map's `mmap` takes whole pages) and records it under `typeid(T)`.
2. Constructs `T(args...)` there with placement-new.
3. Returns a `std::shared_ptr<T>` that shares ownership of the memory with
   the instance.

Nothing touches BPF here. A UDP-only program, an RDMA program, or a single
node without kernel-side routines never needs the capability.

!!! danger "One state per type"
    A second `create_state<T>` for the same `T` throws `LogicError`
    (`bad-argument`, "a state of type … exists: one create_state<T> per
    type"). A kernel-side routine names its state by the type its DSL
    expressions use, so two states of one type would be ambiguous. Several
    types coexist, each with its own memory and, once offloaded, its own
    map. Share the `shared_ptr` across handlers.

## Use it from user space

The returned `shared_ptr<T>` behaves like any other. Pass it into your
callbacks by reference or by copy:

```cpp
auto state = instance.create_state<SharedState>();

instance.cron(1s, async::Policy::LOW_POWER, [state] {
  cout << "current marker=" << state->marker << " untouched=" << state->untouched << endl;
});
```

## Use it from a kernel-side routine: the offload

Kernel-side routines name `SharedState` member pointers in the [DSL](dsl.md).
The first registration (`receive_kernel`, `ack_kernel`, `quorum_kernel`,
`timeout_kernel`) whose condition or updates name `SharedState`:

1. Creates the state's eBPF map: `xdp::StateMap`, a one-entry
   `BPF_MAP_TYPE_ARRAY` of `sizeof(SharedState)` bytes with `BPF_F_MMAPABLE`.
2. Copies the object's bytes out, maps the map's pages over the same address
   (`MAP_SHARED | MAP_FIXED`), and copies the bytes back in. The `shared_ptr`
   you hold still points at the state; what you wrote before the offload is
   what the kernel reads after it.
3. Binds the routine's program to the map by descriptor. Every later routine
   that names `SharedState` binds to the same map; a routine that names no state
   binds none.

```cpp
instance.ack_kernel<Message>(
    meta::Condition("{} == 3", &Message::kind),
    { U("{} = 100", &Message::value),
      U("{} = 3",   &SharedState::marker) });   // offloads SharedState, then writes into it
```

After the eBPF program runs, the user-space `state->marker` reflects the kernel's
write. There is no copy: the bytes are the same.

Three refusals at registration:

- A routine whose condition and updates name two `State` types is refused
  with `LogicError` (`bad-argument`, "a kernel-side routine reads one
  state"). An `Updates` list naming two types is refused by
  `Updates::state_type()` the same way, and one expression naming two types
  does not compile.
- A routine naming a state type that was never created is refused with
  `LogicError` (`bad-argument`, "no state of type …: `create_state<T>()`
  before the kernel-side routine that reads it").
- A map the kernel refuses to create or map is `EnvironmentError`
  (`xdp-setup`). The state then stays plain and the routine is not
  registered.

## Synchronisation

There is no implicit synchronisation between user-space reads and writes
and the kernel's writes from XDP programs. Possible strategies:

- A single-writer convention: only the kernel writes `state->marker`, and user
  space only reads it.
- `std::atomic_ref<T>` on the user-space side for fields the kernel may also
  touch. Atomic semantics on the kernel side would need eBPF atomics, which
  the DSL does not express.
- Periodic snapshots: copy the state in user space behind a mutex.

The offload itself copies the bytes out and back in on the registering
thread. A writer on another thread during a registration would lose its
writes; the library's one-thread rule, in
[Concurrency](../internals/concurrency.md), already forbids it.

If you need a safer abstraction, build it on top of `create_state`; the core
stays minimal.

## Lifetime

The memory behind a state is owned jointly by the instance and every
`shared_ptr` handed out:

- The state lives while the instance or any handle does. A handle may
  outlive the instance: the last owner runs `T::~T()` and unmaps.
- The instance owns the map's descriptor and closes it when it dies. The
  kernel keeps the map while a loaded program or a mapping refers to it, so a
  surviving handle still reads valid memory (the map's pages, if offloaded).
- Kernel-side programs hold their own reference to the map (libbpf
  duplicates the descriptor at load), independent of the handle.

In practice the pattern is "construct once at the top of `main`, hold until
the process exits".
