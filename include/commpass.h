#pragma once

#include "commpass/options.h"
#include "meta/condition.h"
#include "meta/lambda.h"
#include "meta/payload_tag.h"
#include "meta/receive_action.h"
#include "meta/state.h"
#include "meta/update.h"
#include "runtime/actions/routine_table.h"
#include "runtime/async/timer_handle.h"
#include "runtime/async/types.h"
#include "runtime/registers/register.h"
#include "xdp/quorum_handle.h"

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <typeindex>
#include <utility>
#include <vector>

/*
 * The facade's header (layer 9, the top of the include tree): the `Commpass` class, whose doc block says what an
 * instance does. The public interface comes first. The hooks its templates go through are private and declared last.
 * The examples and the protocol cores are its users.
 */

namespace test_support {
struct LoopAccess;
struct StateAccess;
}  // namespace test_support

namespace commpass::system {
class Cluster;
class LocalSystem;
}  // namespace commpass::system

namespace commpass::backends {
class Backend;
}  // namespace commpass::backends

namespace commpass::xdp {
class Dispatcher;
}  // namespace commpass::xdp

namespace commpass {

/**
 * The facade: an instance discovers the cluster, selects and constructs the backend through the registry, registers
 * the routines, the timers, the states and the registers, and runs the receive loop. One instance per process is the
 * common shape; several coexist when each binds its own port (\see init). Its state lives behind one pointer: the
 * header includes only what its signatures need, and an instance moves.
 */
class Commpass {
 public:
  using Options = detail::CommpassOptions;

  /**
   * The peer list `init` takes: one `(name, ip[:port])` pair per node of the cluster, this node included. The entry
   * whose endpoint is this process's names it (\see system::resolve_peer_list).
   */
  using RemoteNodesList = std::vector<std::pair<std::string, std::string>>;

  /**
   * The user-space routines of this instance (the loop's table): the registrations below land in it, and its counters
   * are the keyed quorum's `quorum_evictions()` and `quorum_late_votes()` (\see quorum). Public so that a protocol or
   * a test reads them; what a protocol registers goes through the methods below.
   */
  RoutineTable &routines();

  /**
   * The default and copy constructors are deleted: an instance is created by `init` and owns a NIC's resources. It
   * moves: a pointer swap, after which every reference an accessor handed out is still valid.
   */
  Commpass() = delete;
  Commpass(const Commpass &) = delete;
  Commpass &operator=(const Commpass &) = delete;

  /** Move the instance: a pointer swap; the moved-from instance has nothing, and its `stop()` is a no-op. */
  Commpass(Commpass &&) noexcept;

  /** Move-assign the instance: the same swap; the assigned-over instance's resources are released. */
  Commpass &operator=(Commpass &&) noexcept;
  ~Commpass();

  /**
   * Initialize an instance: the local system on `default_interface`, then the discovery of the peers and the choice
   * of the backend. The peers are found by `discovery::discover` (the bootstrap round) and the backend chosen through
   * the registry (`choose_backend`). Only `default_interface` is described; the host's other interfaces are not
   * touched.
   *
   * The XDP probe runs only when a decision needs it. At `init` that is when AF_XDP is a candidate: asked for, or
   * automatic on a process that may attach XDP programs. Later, a kernel-side routine's registration or a request for
   * the dispatcher runs it. A single node without kernel-side routines and a UDP- or RDMA-only program run without
   * root. Several instances may live in one process when each binds its own port.
   *
   * \param default_interface the interface this node's data path uses
   * \param remote_nodes the peer list, this node included (\see RemoteNodesList); empty for a single node
   * \param options the instance's options
   * \return the instance
   * \throws `ConfigError` (`unknown-backend`) when `Options::backend` names a kind no backend is registered for.
   * \throws `ConfigError` (`one-process-per-host`) when the backend asked for serves one process per host and the
   * list puts two processes on one host.
   * \throws `ConfigError` (`invalid-option`) when `Options::port` is 0: not an identity, since the record would
   * advertise a port other than the bound one.
   * \throws `ConfigError` (`udp-multicast-group`) when `Options::udp_multicast_group` is not a multicast address.
   * \throws `ConfigError` (`invalid-option`) when `default_interface` is empty.
   * \throws `EnvironmentError` (`no-interface`) when `default_interface` is not an interface of the host, or a peer
   * list is given and the interface has no IPv4 address.
   * \throws `EnvironmentError` (`interface-query`) when the kernel refuses an ethtool query of the interface's
   * features.
   * \throws `EnvironmentError` (`loop-descriptor`) when the loop's wake descriptor cannot be created.
   * \throws `ConfigError` (`queues`) when a queue of the configuration is not on the interface.
   * \throws `EnvironmentError` (`xdp-attach`) when the probe runs without the privilege, or the interface stays busy
   * for the whole probe window.
   * \throws `ConfigError` (`invalid-address`) when a peer-list entry is malformed, or two name the same endpoint.
   * \throws `ConfigError` (`peer-list-without-self`) when the list is not empty and no entry is this process.
   * \throws `ConfigError` (`invalid-option`) when the interface has an RDMA port and a number of `Options::arena` is
   * above 65535, the most the discovery record carries.
   * \throws `EnvironmentError` (`socket-setup`) when the discovery socket cannot be created or bound: a busy port,
   * for instance.
   * \throws `EnvironmentError` (`socket-io`) when a send or a receive of discovery fails.
   * \throws `ConfigError` (`peer-list-mismatch`) when a peer's list differs from this node's.
   * \throws `EnvironmentError` (`peer-unreachable`) when `Options::bootstrap_timeout` expires with peers missing.
   * \throws `ConfigError` (`backend-unavailable`) when the backend asked for is not usable by every node. What the
   * backend's constructor throws propagates.
   */
  static Commpass init(const std::string &default_interface, const RemoteNodesList &remote_nodes = {},
                       const Options &options = {});

  /** This node: its interface, its port, its role, the facts discovery exchanged. Stable for the instance's life. */
  [[nodiscard]] system::LocalSystem &local_system() noexcept;

  /** \see local_system */
  [[nodiscard]] const system::LocalSystem &local_system() const noexcept;

  /** The cluster: this node and the discovered peers by position. Stable for the instance's life. */
  [[nodiscard]] system::Cluster &cluster() noexcept;

  /** \see cluster */
  [[nodiscard]] const system::Cluster &cluster() const noexcept;

  /** The backend the registry chose. \throws `ConfigError` (`plane-unsupported`) when the instance is a single node,
   * which has no backend. */
  [[nodiscard]] backends::Backend &backend();

  /** \see backend */
  [[nodiscard]] const backends::Backend &backend() const;

  /** The backend kind the registry chose at init (\see choose_backend). On a single node, which chose none, it returns
   * UDP, the field's default. */
  [[nodiscard]] backends::Kind backend_kind() const noexcept;

  /**
   * The interface's one XDP program: the dispatcher the kernel-side routines and the AF_XDP socket attach into,
   * probed and attached on the first call. A UDP-only program that registers no kernel-side routine never attaches
   * it.
   * \throws `EnvironmentError` (`xdp-attach`) when the probe or the attach is refused: no privilege, a busy interface.
   * \throws `EnvironmentError` (`xdp-setup`) when the dispatcher's object cannot be loaded.
   */
  [[nodiscard]] xdp::Dispatcher &xdp_dispatcher();

  /**
   * Create the application state of type `T`.
   *
   * The state is plain, page-aligned memory owned by the instance: no BPF map and no `CAP_BPF` while no kernel-side
   * routine names the members of `T`. The first registration whose condition or updates name them creates the
   * state's eBPF map: a one-entry mmapable array of `sizeof(T)` bytes. The bytes move into it under the same address
   * and the routine is bound to it. The kernel and user space share them from then on, and the handle returned here
   * stays valid throughout. A program that registers no kernel-side routine pays nothing for its state.
   *
   * One state per type: a second `create_state<T>` of the same `T` throws `LogicError` (`bad-argument`). Several
   * types coexist, each offloaded on its own. The handle may outlive the instance: the memory lives while the instance
   * or any handle does, and the last owner runs `~T` and unmaps.
   *
   * \tparam T a standard-layout type deriving from `commpass::State` (`is_state_v<T>`)
   * \param args forwarded to the constructor of `T`; what it throws propagates, and the state is forgotten
   * \return the handle: a shared pointer to the object
   * \throws `LogicError` (`bad-argument`) when a state of the type exists: one `create_state<T>` per type.
   * \throws `EnvironmentError` (`allocation`) when the pages cannot be mapped.
   */
  template<typename T, typename... Args>
    requires is_state_v<T>
  std::shared_ptr<T> create_state(Args &&...args) {
    std::shared_ptr<void> memory = allocate_state(typeid(T), sizeof(T));
    T *state = nullptr;
    try {
      state = new (memory.get()) T(std::forward<Args>(args)...);
    } catch (...) {
      memory.reset();
      discard_state(typeid(T));
      throw;
    }
    arm_state(typeid(T), [](void *object) { static_cast<T *>(object)->~T(); });
    return std::shared_ptr<T>(std::move(memory), state);
  }

  /**
   * Create a replicated raw register: one independent slot per replica (the cluster's `system::Role::MEMBER` nodes)
   * and the read, write and compare-and-swap primitives, each acting on one slot. A `system::Role::CLIENT` node
   * creates the register like every other node and issues the same operations, but hosts no slot, never serves and
   * owns no rank. Its handle's `self()` throws; `wid()`, the writer id, is the identity every node has.
   *
   * The register is a building block, not a shared variable. It makes no consistency promise: every operation names
   * the replica it acts on, and the replicas can and will disagree. It guarantees two things. Each operation runs
   * exactly once at the replica it names: a retransmission is replayed from the replica's reply cache. A rank names
   * the same node everywhere. A linearizable register on top (quorum fan-out, tags, write-back) is the caller's job;
   * the ABD reference implementation is `examples/protocols/abd_core.h`.
   *
   * Every node creates the same registers between `init` and `run`. The register id is the hash of its name:
   * message-plane registers pair by name whatever the creation order. A replica holding another register under the
   * id fails the batch: the blocking await throws `ConfigError` (`register-mismatch`). The one-sided word index is
   * consumed in creation order, so the one-sided registers are created in the same order on every node. Operations
   * are issued on the loop thread (a blocking await is a step of the loop); \see
   * docs/internal/programming-model/registers.md.
   *
   * The plane is `registers::Plane::AUTO` by default: the one-sided plane when every gate holds, the message plane
   * otherwise. The gates: an 8-byte value, a backend with the plane, atomics on the local device, a word left on
   * every replica's advertised plane. The choice is logged once at INFO with the gate that decided it, and read back
   * through `registers::Register<T>::plane()`. `registers::Plane::MESSAGE` serves every operation from the replica's
   * receive loop and works on every backend. `registers::Plane::ONE_SIDED` serves one 8-byte word straight from the
   * replica's NIC, costing that replica no CPU; it is available only on RDMA with atomics everywhere. An explicit
   * request throws, naming the requirement that failed, rather than degrading silently (\see one_sided_supported).
   *
   * \tparam T the value type: trivially copyable, default-constructible, at most `registers::MAX_VALUE_SIZE` bytes
   * (exactly 8 for `registers::Plane::ONE_SIDED`), with unique object representations. A cas compares
   * representations (the replica all `sizeof(T)` bytes, the NIC the whole word), so two equal values of a padded `T`
   * could compare unequal on the padding. \see registers::Register
   * \param name the register's name, unique per instance
   * \param options the register's plane and its retransmission tunables
   * \return a copyable handle carrying the primitives and `batch()`
   * \throws `ConfigError` (`register-config`) when the cluster cannot host the register. The rules:
   * - the name is free: a second register of the name is refused;
   * - the value size is in 1..`registers::MAX_VALUE_SIZE`;
   * - the retransmission options are in range, whatever the plane: a positive floor at most a positive ceiling, and
   *   `give_up_after` ceilings that fit in nanoseconds (\see registers::RegisterOptions);
   * - the cluster has a replica: a cluster of only CLIENT-role nodes has nobody to host a slot;
   * - the cluster has at most 64 members (checked when the first register constructs the engine);
   * - an explicit `registers::Plane::ONE_SIDED` is one 8-byte word with a word left on every replica.
   * \throws `ConfigError` (`register-tag-collision`) when another register's name hashes to the same id.
   * \throws `ConfigError` (`plane-unsupported`) when `registers::Plane::ONE_SIDED` is asked for and the backend has no
   * one-sided plane, or the local NIC lacks one-sided atomics.
   */
  template<typename T>
  registers::Register<T> create_register(const std::string &name, const registers::RegisterOptions &options = {}) {
    registers::Engine &engine = register_engine();
    return {engine, engine.create(name, sizeof(T), options)};
  }

  /** \return the number of nodes in the cluster (self included), whatever their `system::Role`: the size of the
   *  writer-id space (\see registers::Register::wid), not of the replica set. */
  [[nodiscard]] std::size_t cluster_size() const noexcept;

  /**
   * Whether `registers::Plane::ONE_SIDED` registers can be created here at all: a backend with the one-sided plane
   * (RDMA), a local device serving atomics, and every replica peer advertising a non-empty atomic plane. A
   * CLIENT-role peer advertises 0 and does not veto. Constructs the register engine on the first call.
   * \return true when one-sided registers are available.
   * \throws `ConfigError` (`register-config`) when the cluster has more than 64 members, the engine's bound.
   */
  [[nodiscard]] bool one_sided_supported();

  /**
   * How many further one-sided registers this cluster can host: the smallest atomic plane any replica advertised,
   * minus the words already handed out. Constructs the register engine on the first call.
   * \return the remaining word count; 0 when one-sided registers are unsupported.
   * \throws `ConfigError` (`register-config`) when the cluster has more than 64 members, the engine's bound.
   */
  [[nodiscard]] std::size_t one_sided_words_left();

  /**
   * The backend's passive slots: one-sided writes into a peer's landing area and reads out of it. The detectors'
   * write and read planes run over it.
   * \throws `ConfigError` (`plane-unsupported`) when the backend has no remote memory, or the instance is a single
   * node, which has no backend.
   */
  [[nodiscard]] backends::RemoteMemory &remote_memory();

  /**
   * The backend's one-sided plane: the atomic words, the posted operations the register engine batches and the
   * blocking word verbs.
   * \throws `ConfigError` (`plane-unsupported`) when the backend has no one-sided plane, or the instance is a single
   * node, which has no backend.
   */
  [[nodiscard]] backends::OneSided &one_sided();

  /**
   * Whether kernel-side routines can be registered on this instance. Three facts must hold:
   * - an offload plane: the backend's, or the interface's on a single node (RDMA and a plug-in without one have none);
   * - a kernel that loads XDP programs for this process;
   * - an interface that takes one.
   * The last fact is the XDP probe (an attach and detach of a trivial program), run here on the first call when no
   * earlier decision needed it. The first two are read first: for a process without the privilege, or a backend without
   * an offload, the call returns false without touching the interface.
   * \throws `EnvironmentError` (`xdp-attach`) when another program holds the interface for the whole probe window: a
   * busy interface is never read as no support.
   */
  [[nodiscard]] bool is_kernel_action_supported();

  /**
   * Register a kernel-side receive routine: at the XDP hook, a packet of type `Payload` that passes `condition` runs
   * `updates`, then `action` decides what the program does with it. The program is generated per registration,
   * compiled through the store and attached into a slot of the interface's dispatcher. A matching packet never reaches
   * user space unless `action` passes it.
   *
   * \tparam Payload the payload type
   * \param condition the condition a packet must pass, on the payload and the state
   * \param updates the updates run when the condition holds
   * \param action what the program does with the packet afterwards: DROP by default, RETX echoes it to its sender,
   * PASS hands it to the stack
   * \return the handle: `remove()` detaches the routine
   * \throws `ConfigError` (`payload-tag-collision`) when another payload type holds the tag of `Payload`.
   * \throws `ConfigError` (`plane-unsupported`) when kernel-side routines cannot run here: no privilege to attach XDP
   * programs, or a backend or an interface without the plane (\see is_kernel_action_supported).
   * \throws `LogicError` (`bad-argument`) when the condition and the updates name two State types, or name a state no
   * `create_state<T>` created.
   * \throws `ConfigError` (`dsl-field`) when an expression names a field of another type, or past the payload or the
   * state.
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the routine's program;
   * the message names the user-space twin, `receive`, which needs no compiler. What the generation, the compiler, the
   * verifier and the attach throw propagates.
   */
  template<typename Payload>
  backends::OffloadHandle receive_kernel(const meta::Condition &condition, const meta::Updates &updates,
                                         meta::ReceiveAction action = meta::ReceiveAction::DROP) {
    routines().claim(meta::tag_of<Payload>(), meta::type_name<Payload>());  // before any program is generated
    return register_kernel_receive(sizeof(Payload), meta::tag_of<Payload>(), condition, updates, action);
  }

  /**
   * Register a kernel-side ack routine: `receive_kernel` with `meta::ReceiveAction::RETX`. A packet of type `Payload`
   * that passes `condition` runs `updates`, then goes back to its sender with the addresses swapped.
   *
   * \tparam Payload the payload type
   * \param condition the condition a packet must pass
   * \param updates the updates run when the condition holds
   * \return the handle: `remove()` detaches the routine
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the routine's program;
   * the message names the user-space twin, `ack`, which needs no compiler. The other throws are `receive_kernel`'s.
   * \see receive_kernel
   */
  template<typename Payload>
  backends::OffloadHandle ack_kernel(const meta::Condition &condition, const meta::Updates &updates) {
    return receive_kernel<Payload>(condition, updates, meta::ReceiveAction::RETX);
  }

  /**
   * Register a kernel-side quorum routine: `quorum` at the XDP hook. The sender of a matching packet joins the tally,
   * once per sender position (two processes on one host are two voters). The updates run exactly once, on the packet
   * of the `min_quorum`-th distinct sender; every other matching packet is dropped. This form has one round; the
   * handle's `reset()` opens the next.
   *
   * \tparam Payload the payload type
   * \param min_quorum the distinct senders that fire the updates (at least 1)
   * \param condition the condition a vote must pass
   * \param updates the updates run on the firing packet
   * \return the handle: `reset()` forgets the round, `tally()` reads it, `remove()` detaches the routine
   * \throws `LogicError` (`bad-argument`) when `min_quorum` is 0.
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the routine's program;
   * the message names the user-space twin, `quorum`, which needs no compiler. The other throws are `receive_kernel`'s.
   * \see receive_kernel
   */
  template<typename Payload>
  xdp::QuorumHandle quorum_kernel(std::size_t min_quorum, const meta::Condition &condition,
                                  const meta::Updates &updates) {
    routines().claim(meta::tag_of<Payload>(), meta::type_name<Payload>());  // before any program is generated
    return register_kernel_quorum(min_quorum, sizeof(Payload), meta::tag_of<Payload>(), condition, updates,
                                  meta::Expression("0"), 1);
  }

  /**
   * Register a keyed kernel-side quorum routine: one round per key. The round of a packet is read from its payload
   * (or the state) by the expression `key`: an op number, a view. Each round runs the updates exactly once, on the
   * packet of its `min_quorum`-th distinct sender. The rounds live in a map of `rounds` entries, a key's entry
   * `key % rounds`, and keys increase. A packet whose key is greater than its entry's claims the entry; a packet whose
   * key is smaller is a late vote and is dropped.
   *
   * \tparam Payload the payload type
   * \param min_quorum the distinct senders that fire a round's updates (at least 1)
   * \param key the round of a packet, an expression over the payload, such as `meta::Expression("{}", &Payload::op)`
   * \param condition the condition a vote must pass
   * \param updates the updates run on a round's firing packet
   * \param rounds how many rounds the map holds (at least 1; `actions::Quorum::DEFAULT_ROUNDS` = 64)
   * \return the handle: `reset()` forgets every round, `tally(key)` reads one, `remove()` detaches the routine
   * \throws `LogicError` (`bad-argument`) when `min_quorum` or `rounds` is 0.
   * \throws `ConfigError` (`dsl-field`) when `key` names a field of another type.
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the routine's program;
   * the message names the user-space twin, `quorum`, which needs no compiler. The other throws are `receive_kernel`'s.
   * \see quorum_kernel
   */
  template<typename Payload>
  xdp::QuorumHandle quorum_kernel(std::size_t min_quorum, const meta::Expression &key, const meta::Condition &condition,
                                  const meta::Updates &updates, std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS) {
    routines().claim(meta::tag_of<Payload>(), meta::type_name<Payload>());  // before any program is generated
    return register_kernel_quorum(min_quorum, sizeof(Payload), meta::tag_of<Payload>(), condition, updates, key,
                                  rounds);
  }

  /**
   * Register a kernel-side timeout routine: absence detection at the XDP hook. A kernel timer is armed at
   * registration and re-armed by every packet of type `Payload` that passes `condition`. When `timeout` elapses with
   * no matching packet, the kernel runs `expiry_updates` in the timer callback and re-arms, so continued silence
   * fires once per window. A matching packet may run `packet_updates` (stamping a counter into the shared state, say)
   * before the dispatcher performs `action`; an echo (RETX) swaps the addresses like the receive program's. Both the
   * arrival and the decision run in the kernel; user space only reads the resulting state.
   *
   * The arming at registration is a syscall program the kernel runs once, so a peer that never sends is suspected
   * after one window. Where the kernel's probe refuses syscall programs, the first matching packet arms the timer
   * instead, and the registration says so with a WARNING. Syscall programs are 5.14's and the timer map 5.15's, so a
   * kernel that loads the program has them; the fallback covers a refused probe. An arming that throws removes the
   * routine again, and the exception reaches the caller as every registration's does.
   *
   * The expiry callback has no packet context: `expiry_updates` may name State-derived fields alone, checked at
   * registration by the fields the updates recorded.
   *
   * \tparam Payload the payload type that feeds the deadline
   * \param timeout the silence window
   * \param condition the condition a packet must pass to re-arm the deadline
   * \param expiry_updates the updates run in the kernel when the window expires (state fields alone)
   * \param packet_updates the updates run on each matching packet
   * \param action what the program does with a matching packet afterwards (DROP by default)
   * \return the handle: `remove()` detaches the routine
   * \throws `ConfigError` (`kernel-routine-shape`) when `expiry_updates` names a packet field.
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the routine's program;
   * the message names the user-space twin, `timeout`, which needs no compiler. The other throws are `receive_kernel`'s.
   * \see receive_kernel
   */
  template<typename Payload>
  backends::OffloadHandle timeout_kernel(std::chrono::nanoseconds timeout, const meta::Condition &condition,
                                         const meta::Updates &expiry_updates,
                                         const meta::Updates &packet_updates = meta::Updates({}),
                                         meta::ReceiveAction action = meta::ReceiveAction::DROP) {
    routines().claim(meta::tag_of<Payload>(), meta::type_name<Payload>());  // before any program is generated
    return register_kernel_timeout(static_cast<std::uint64_t>(timeout.count()), sizeof(Payload),
                                   meta::tag_of<Payload>(), condition, expiry_updates, packet_updates, action);
  }

  /**
   * Register a receive routine: when a frame of `Payload` arrives, `condition` is checked, and when it passes
   * `update` runs. Both run on the loop thread, inside the poll that delivered the frame.
   *
   * \tparam Payload the payload type
   * \tparam CondFunc the condition's type, deduced
   * \tparam UpdateFunc the update's type, deduced
   * \param condition the condition, `bool(net::Position, const Payload &)`; `std::true_type{}` always holds
   * \param update the update, `void(net::Position, Payload &)`, or `void(net::Position, Payload &, net::Frame<> &)`
   * when the routine wants the frame it rode in on. It may `take()` the frame and keep the slot past the callback as
   * a `net::Held`.
   * \throws `ConfigError` (`payload-tag-collision`) when another payload type holds the tag of `Payload`.
   */
  template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
  void receive(CondFunc &&condition, UpdateFunc &&update) {
    routines().register_receive<Payload>(std::forward<CondFunc>(condition), std::forward<UpdateFunc>(update));
  }

  /**
   * Register a quorum routine: when a frame of `Payload` passes `condition`, the position of its sender joins the
   * tally, once per sender. The update runs exactly once, on the frame of the `min_quorum`-th distinct sender; later
   * frames, repeat votes included, run nothing. This form has one round: a protocol with many rounds in flight uses
   * the keyed form below.
   *
   * \tparam Payload the payload type
   * \tparam CondFunc the condition's type, deduced
   * \tparam UpdateFunc the update's type, deduced
   * \param min_quorum the distinct senders that fire the update (at least 1)
   * \param condition the condition, `bool(net::Position, const Payload &)`
   * \param update the update, `void(net::Position, Payload &)`, or the three-parameter form with the frame (\see
   * receive)
   * \throws `LogicError` (`bad-argument`) when `min_quorum` is 0.
   * \throws `ConfigError` (`payload-tag-collision`) when another payload type holds the tag of `Payload`.
   * \see receive
   */
  template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
  void quorum(std::size_t min_quorum, CondFunc &&condition, UpdateFunc &&update) {
    routines().register_quorum<Payload>(min_quorum, cluster(), std::forward<CondFunc>(condition),
                                        std::forward<UpdateFunc>(update));
  }

  /**
   * Register a keyed quorum routine: one tally per round, the round of a frame read from its payload by `key` (an op
   * number, a view). Each round runs `update` exactly once, on the frame of its `min_quorum`-th distinct sender. The
   * rounds live in a direct-mapped table of `rounds` entries, a key's entry `key % rounds`, and keys increase. A
   * frame whose key is greater than its entry's claims the entry; a round displaced before it fired is counted in
   * `routines().quorum_evictions()`. A frame whose key is smaller is a late vote, counted in
   * `routines().quorum_late_votes()` and dropped. The routine table is public for the reading (\see routines). Size
   * `rounds` to the rounds a protocol keeps in flight (the VR example passes its window).
   *
   * \tparam Payload the payload type
   * \tparam KeyFunc the key's type, deduced
   * \tparam CondFunc the condition's type, deduced
   * \tparam UpdateFunc the update's type, deduced
   * \param min_quorum the distinct senders that fire a round's update (at least 1)
   * \param key the round of a frame, `std::uint64_t(const Payload &)`
   * \param condition the condition, `bool(net::Position, const Payload &)`
   * \param update the update, `void(net::Position, Payload &)`, or the three-parameter form with the frame (\see
   * receive)
   * \param rounds how many rounds the table holds (at least 1; `actions::Quorum::DEFAULT_ROUNDS` = 64)
   * \throws `LogicError` (`bad-argument`) when `min_quorum` or `rounds` is 0.
   * \throws `ConfigError` (`payload-tag-collision`) when another payload type holds the tag of `Payload`.
   * \see quorum
   */
  template<typename Payload, meta::round_key<Payload> KeyFunc, meta::is_condition<Payload> CondFunc,
           meta::is_update<Payload> UpdateFunc>
  void quorum(std::size_t min_quorum, KeyFunc &&key, CondFunc &&condition, UpdateFunc &&update,
              std::size_t rounds = actions::Quorum::DEFAULT_ROUNDS) {
    routines().register_quorum<Payload>(min_quorum, cluster(), actions::Quorum::Rounds{rounds},
                                        std::forward<KeyFunc>(key), std::forward<CondFunc>(condition),
                                        std::forward<UpdateFunc>(update));
  }

  /**
   * Register an ack routine: when a frame of `Payload` passes `condition`, `update` runs, then the frame goes back to
   * its sender. The update is required: an echo that changes nothing passes a lambda that does nothing.
   *
   * \tparam Payload the payload type
   * \tparam CondFunc the condition's type, deduced
   * \tparam UpdateFunc the update's type, deduced
   * \param condition the condition, `bool(net::Position, const Payload &)`
   * \param update the update, `void(net::Position, Payload &)`, or the three-parameter form with the frame. The frame
   * is not takable here: the ack re-sends it, so `take()` throws `frame-not-takable`, and so does a receive's on the
   * same tag (the routine table marks the tag's frames).
   * \throws `ConfigError` (`payload-tag-collision`) when another payload type holds the tag of `Payload`.
   * \throws `ConfigError` (`plane-unsupported`) when the instance is a single node, which has no backend to re-send
   * with.
   * \see receive
   */
  template<typename Payload, meta::is_condition<Payload> CondFunc, meta::is_update<Payload> UpdateFunc>
  void ack(CondFunc &&condition, UpdateFunc &&update) {
    routines().register_ack<Payload>(backend(), std::forward<CondFunc>(condition), std::forward<UpdateFunc>(update));
  }

  /**
   * Add a periodic timer to the instance's loop: `function(args...)` runs every `interval` on the loop thread, in
   * deadline order with the other timers. A late run rebases the next to now + interval; no thread per timer. The
   * precision is the loop's wake latency, which the policy sets: a HIGH_THROUGHPUT timer makes the loop spin. Armed at
   * once; the handle re-arms or stops it.
   *
   * \tparam Function the callable's type
   * \tparam Args the arguments' types
   * \param interval the interval between runs
   * \param policy the policy (AUTO resolves by the interval)
   * \param function the callable to run
   * \param args the arguments, bound with `std::bind_front` (copied into the timer; wrap one in `std::ref` to share
   * it)
   * \return the timer's handle, by value; valid for the life of the instance
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's: the first that ran or
   * stepped it.
   */
  template<typename Function, typename... Args>
    requires std::invocable<Function &, Args &...>
  async::TimerHandle cron(async::Duration interval, async::Policy policy, Function &&function, Args &&...args) {
    return add_cron(
        interval, policy,
        [body = std::bind_front(std::forward<Function>(function), std::forward<Args>(args)...)] mutable { body(); });
  }

  /**
   * Add a one-shot timer to the instance's loop: `function(args...)` runs once, `duration` after the arming, on the
   * loop thread. Armed at once; the handle's `reset()` re-arms it, whether or not it has fired, `arm(after)` with
   * another duration, `stop()` disarms it.
   *
   * \tparam Function the callable's type
   * \tparam Args the arguments' types
   * \param duration the wait before the callable runs
   * \param policy the policy (AUTO resolves by the duration)
   * \param function the callable to run
   * \param args the arguments, bound with `std::bind_front` (copied into the timer; wrap one in `std::ref` to share
   * it)
   * \return the timer's handle, by value; valid for the life of the instance
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's: the first that ran or
   * stepped it.
   */
  template<typename Function, typename... Args>
    requires std::invocable<Function &, Args &...>
  async::TimerHandle timeout(async::Duration duration, async::Policy policy, Function &&function, Args &&...args) {
    return add_timeout(
        duration, policy,
        [body = std::bind_front(std::forward<Function>(function), std::forward<Args>(args)...)] mutable { body(); });
  }

  /**
   * Run one iteration of the instance's loop (\see runtime::Loop::step): the posted tasks, the due timers, then up to
   * eight frames dispatched to the routines. When nothing happened, wait for the nearest deadline, `timeout` or an
   * event. A program that drives its own loop calls this instead of `run()`.
   * \param timeout the longest wait when nothing happened; nullopt waits for the nearest deadline or an event
   * \return whether it did anything.
   * \throws `LogicError` (`reentrant-step`) when called from inside a routine, a timer or a posted task.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's: the first thread that ran
   *         or stepped the loop is its thread for the loop's life.
   */
  bool step(std::optional<async::Duration> timeout = std::nullopt);

  /**
   * Run `task` on the loop thread at the start of its next iteration, from any thread (\see runtime::Loop::post).
   * After `stop()` it is dropped and counted.
   * \param task what to run; it must not block the loop
   */
  void post(std::function<void()> task);

  /**
   * Set the system configuration `run()` applies: the isolation level, the kernel-isolated cores' policy, the power
   * level, the cores and the queues. The placement is constructed in the prologue of `run()` from the configuration
   * in force, and the loop takes the power level as its wait floor. Call it after `init` and before `run()`. `queues`
   * is fixed at `init` and must be given back unchanged.
   * \param configuration the configuration to put in force
   * \return this instance
   * \throws `LogicError` (`config-after-run`) when `run()` has run.
   * \throws `ConfigError` (`queues`) when `queues` differs from the list `init` had.
   */
  Commpass &config_options(const system::SystemConfiguration &configuration);

  /** The system configuration in force: `Options::system`, or the last `config_options`. */
  [[nodiscard]] const system::SystemConfiguration &system_configuration() const noexcept;

  /**
   * Run the instance: the prologue once per instance, then the loop. The prologue, in order:
   * - the placement, constructed from the configuration in force and applied. Under a level other than NONE the
   *   calling thread is pinned to the first of the instance's cores (`system::Placement::apply`);
   * - the interrupts, under a level other than NONE. When the configuration names exactly one queue, its vector goes
   *   on one of the instance's cores. Under HIGH_PERFORMANCE every other vector of the NIC moves off them. A vector
   *   that cannot be read or moved is a WARNING, not a throw (\see system::place_interrupts);
   * - the power state of the cores, held under HIGH_THROUGHPUT;
   * - the wait floor of the loop, the power level.
   *
   * A prologue that throws undoes what it applied and leaves the instance reconfigurable: `config_options` again,
   * then `run()`. A later `run()` after `stop()`, or after an error left the loop stopped, returns at once and places
   * nothing twice. One instance of the process holds the isolation. While it does, the `run()` of another instance
   * that asks for a level other than NONE throws `ConfigError` (`isolation-in-use`).
   *
   * The loop is `runtime::Loop::run`. Every routine, timer body and posted task runs on the calling thread, one at a
   * time, so a callback that blocks delays every other. A single-node instance has no backend: its loop polls
   * nothing and runs the timers and the posted tasks. What a routine, a timer, a posted task or the backend throws
   * leaves the loop stopped and propagates.
   *
   * The backend's counters are logged when the loop ends, by a return or by an exception. The line is at WARNING when
   * a send was dropped, a completion or a receive failed, a peer was marked unreachable or a slot is still held. A
   * wake-up refused or sent and a `net::Held` released off the loop thread make it a WARNING too. It is at DEBUG
   * otherwise.
   *
   * `run()` returns once `stop()` has been called, after the tasks posted before it. It releases nothing itself. The
   * instance's destructor does, in this order: the register engine, the loop (its timers, its queue, its descriptor),
   * the backend, the instance's share of the XDP dispatcher, the cluster. The power state, the interrupts and the
   * cgroups are restored last.
   * \throws `ConfigError` (`isolation-in-use`) when another instance of this process holds the isolation.
   * \throws `EnvironmentError` (`too-few-cores`) when the level is HIGH_PERFORMANCE on a host with fewer than four
   * cores.
   * \throws `ConfigError` (`isolation`) when an explicit `cores` names a core twice, a core that is not online, or a
   * boot-isolated one under IGNORE.
   * \throws `EnvironmentError` (`isolation`) when no core qualifies, REQUIRE finds no boot-isolated core, the CPUs
   * cannot be read, or the affinity call is refused.
   * \throws `EnvironmentError` (`cgroup-write`) when a cgroup cannot be created, attached or written.
   * \throws `LogicError` (`reentrant-step`) when called from inside a callback of the loop.
   * \throws `LogicError` (`off-loop-thread`) when called from a thread other than the loop's.
   */
  void run();

  /**
   * Ask `run()` to return: safe from any thread, from a callback and from a signal handler. A blocked loop is woken
   * at once. Idempotent; a `stop()` before `run()` makes `run()` return at once; a no-op on a moved-from instance.
   */
  void stop() noexcept;

 private:
  friend struct ::test_support::StateAccess;  // a state's map descriptor and mapped size, for the tests
  friend struct ::test_support::LoopAccess;   // the loop's grace, for the tests
  struct Impl;
  std::unique_ptr<Impl> m_impl;

  /**
   * The constructor every `init` runs, so the object-level initialisation lives here. Its steps: the log level, the
   * option checks, the local system, the role and the port, the XDP probe when a decision needs it, the positions,
   * discovery, the backend. The level is applied before anything else. Private: an instance comes from `init`.
   *
   * \param default_interface the interface this node's data path uses
   * \param remote_nodes the peer list, this node included; empty for a single node
   * \param options the instance's options
   */
  explicit Commpass(const std::string &default_interface, const RemoteNodesList &remote_nodes, const Options &options);

  /**
   * Select the backend through the registry (`backends::Registry::builtin()`): `wanted` when one is given, else the
   * first backend in the registry's order that every node supports and the cluster can address. Then construct it
   * through the registry's factory and give it to the loop. The choice is taken locally after discovery, on records
   * every node holds alike, so every node reaches the same answer; nothing confirms it on the wire.
   *
   * \param wanted the kind `Options::backend` asked for, or nullopt for the registry's choice
   * \return this instance
   * \throws `LogicError` (`internal`) when a register exists already: the register engine holds the backend chosen
   * first.
   * \throws `ConfigError` (`backend-unavailable`) when `wanted` is not usable by every node, or when no backend is.
   */
  Commpass &choose_backend(std::optional<backends::Kind> wanted);

  /**
   * Set the process up, once, at the first `init` of the process. The output of libbpf is routed to the logger at
   * DEBUG, so a rejected XDP program shows the verifier's words. `stdout` is left as the program had it: an example
   * that wants its record lines line-buffered calls `setvbuf` itself.
   */
  static void global_setup();

  // The hooks the public templates go through. They reach the state behind the pointer, so the XDP programs, the
  // state memory and the backends' registry stay out of this header.

  /**
   * Allocate the memory of a new state of `type`: plain pages owned by the instance. They are recorded under the type,
   * so the first kernel-side routine that names it finds and offloads it. The pages are a `mem::StateMemory`,
   * type-erased here so this header does not include `mem/state_memory.h`. The pointer's `get()` is the object's
   * address; its owner is the memory.
   * \param type the state's type
   * \param object_size the size of the state type
   * \return the memory, as a shared pointer to the object's address
   * \throws `LogicError` (`bad-argument`) when a state of the type exists: one `create_state<T>` per type.
   * \throws `EnvironmentError` (`allocation`) when the pages cannot be mapped.
   */
  std::shared_ptr<void> allocate_state(std::type_index type, std::size_t object_size);

  /** Set the destructor the memory of `type` runs on its object when the last owner lets go; called once the object is
   * constructed. */
  void arm_state(std::type_index type, void (*destroy)(void *)) noexcept;

  /** Forget the state of `type`: its object failed to construct. */
  void discard_state(std::type_index type) noexcept;

  /** The descriptor of the state's map: -1 while the state is plain memory or when no state of the type exists (the
   * test hook's view). */
  [[nodiscard]] int state_map_fd(std::type_index type) const noexcept;

  /** The bytes mapped behind the state of `type`; 0 when no state of the type exists (the test hook's view). */
  [[nodiscard]] std::size_t state_mapped_size(std::type_index type) const noexcept;

  /** The offload plane of this instance: the backend's, or the interface's on a single node, which has no backend to
   * lend one. Null when neither has one (RDMA, a plug-in without one). */
  [[nodiscard]] backends::Offload *offload_plane();

  /**
   * Register the kernel-side routine behind `receive_kernel` and `ack_kernel`. \see receive_kernel
   * \param packet_size the payload's size in bytes
   * \param tag the payload type's tag
   * \param condition the condition, on the payload and the state
   * \param updates the updates run when the condition holds
   * \param action what the program does with the frame afterwards (an ack re-sends it)
   */
  backends::OffloadHandle register_kernel_receive(std::size_t packet_size, std::uint16_t tag,
                                                  const meta::Condition &condition, const meta::Updates &updates,
                                                  meta::ReceiveAction action);

  /**
   * Register the kernel-side routine behind `quorum_kernel`. \see quorum_kernel
   * \param min_quorum the distinct senders that fire the updates
   * \param packet_size the payload's size in bytes
   * \param tag the payload type's tag
   * \param condition the condition a vote must pass
   * \param updates the updates run once, on the vote that completes the quorum
   * \param key the round a vote belongs to (the constant `0` for one round)
   * \param rounds the rounds kept open at once
   */
  xdp::QuorumHandle register_kernel_quorum(std::size_t min_quorum, std::size_t packet_size, std::uint16_t tag,
                                           const meta::Condition &condition, const meta::Updates &updates,
                                           const meta::Expression &key, std::size_t rounds);

  /**
   * Register the kernel-side routine behind `timeout_kernel`. \see timeout_kernel
   * \param timeout_ns the deadline, re-armed by every matching frame
   * \param packet_size the payload's size in bytes
   * \param tag the payload type's tag
   * \param condition the condition a frame must pass to re-arm the deadline
   * \param expiry_updates the updates run when the deadline passes (state fields alone)
   * \param packet_updates the updates run on a matching frame
   * \param action what the program does with a matching frame afterwards
   */
  backends::OffloadHandle register_kernel_timeout(std::uint64_t timeout_ns, std::size_t packet_size, std::uint16_t tag,
                                                  const meta::Condition &condition, const meta::Updates &expiry_updates,
                                                  const meta::Updates &packet_updates, meta::ReceiveAction action);

  /** The loop's BALANCED grace (Options::balanced_grace; the test hook's view). */
  [[nodiscard]] async::Duration grace() const noexcept;

  /** Add a cron to the instance's loop. \see runtime::Loop::cron */
  async::TimerHandle add_cron(async::Duration interval, async::Policy policy, std::function<void()> body);

  /** Add a timeout to the instance's loop. \see runtime::Loop::timeout */
  async::TimerHandle add_timeout(async::Duration duration, async::Policy policy, std::function<void()> body);

  /** The register engine, constructed on first use. */
  registers::Engine &register_engine();
};

}  // namespace commpass
