#include "commpass.h"

#include "backends/backend.h"
#include "backends/registry.h"
#include "discovery/bootstrap.h"
#include "mem/state_memory.h"
#include "runtime/loop.h"
#include "runtime/registers/engine.h"
#include "system/cluster.h"
#include "system/configuration.h"
#include "system/cpu/placement.h"
#include "system/cpu/power.h"
#include "system/cpu/topology.h"
#include "system/nic/queue_interrupt.h"
#include "system/peer_list.h"
#include "system/system.h"
#include "utils/error.h"
#include "utils/logger.h"
#include "xdp/attach_mode.h"
#include "xdp/programs/dispatcher.h"
#include "xdp/programs/subprogs/quorum.h"
#include "xdp/programs/subprogs/receive.h"
#include "xdp/programs/subprogs/timeout.h"
#include "xdp/state_map.h"

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeindex>
#include <utility>
#include <vector>

/*
 * The facade's mechanics (layer 9). In order: the members of `Impl`, the process-wide setup, the constructor and
 * `init`, the state hooks, the kernel-side registrations, the counters logged at exit, `run` with its prologue. `Impl`
 * declares its members in the reverse of their destruction order. The constructor's steps: the level, the option
 * checks, the role and the port, the XDP probe when a decision needs it, the positions, discovery, the backend.
 * `commpass.h` documents the contracts.
 */

namespace commpass {

static_assert(detail::DEFAULT_BALANCED_GRACE == runtime::Loop::DEFAULT_GRACE, "the option's default is the loop's");

// The backends' layer cannot include the options header, so `backends::BackendOptions` repeats two defaults of
// `Options`. This is the one file that sees both.
static_assert(backends::BackendOptions{}.udp_socket_buffer == detail::CommpassOptions{}.udp_socket_buffer,
              "BackendOptions repeats the default of Options::udp_socket_buffer");
static_assert(backends::BackendOptions{}.afxdp_umem_frames == detail::CommpassOptions{}.afxdp_umem_frames,
              "BackendOptions repeats the default of Options::afxdp_umem_frames");

struct Commpass::Impl {
  // The members are destroyed in the reverse of their declaration order. The register engine dies before the loop,
  // whose routine table and timers it uses, and the loop before the backend it polls. The backend dies before the
  // dispatcher, whose redirect program an AF_XDP socket refers to, and the dispatcher before the cluster. The power
  // state, the interrupts and the placement are restored last.

  /**
   * Where the loop runs: the CPU model as a member, holding the process's isolation when the configuration asked for
   * a level other than NONE. First, so it is destroyed last: the cgroups are restored after everything else of the
   * instance is gone. Constructed in the prologue of run() from the configuration in force, never before.
   */
  std::optional<system::Placement> placement;

  /**
   * The interrupts moved for the instance's life. The vector of the configured queue goes on the loop core, or the
   * last of the set when the loop spins. Under HIGH_PERFORMANCE every other vector of the data NIC goes off the cores
   * of the instance. Declared after the placement: restored before the cgroups.
   */
  std::vector<system::IrqAffinity> irq_holds;

  /** The cores' power state under power_level HIGH_THROUGHPUT, held from the prologue of run() to the instance's end.
   */
  std::optional<system::PowerHold> power_hold;

  /** The local node plus the discovered peers. */
  system::Cluster cluster;

  /**
   * The interface's one XDP program, shared by the instances of this process on the interface
   * (`xdp::Dispatcher::shared`) and taken on the first call of `dispatcher_ref()`. The kernel-side routines and the
   * AF_XDP socket attach into it. Declared after the cluster (its interface) and before the backend, whose socket
   * refers to its redirect program, so this instance's share dies between. The program itself goes with the last
   * share.
   */
  std::shared_ptr<xdp::Dispatcher> dispatcher;

  /** The interface's XDP offload for a single node, which has no backend to lend one; built on the first kernel-side
   * routine. */
  std::unique_ptr<backends::Offload> offload;

  /**
   * The backend kind the registry chose (the first in its order that every node supports, or the one Options asked
   * for) and the backend it constructed for it. One backend for the whole cluster: every node runs the same choice
   * over the same records.
   */
  backends::Kind kind{backends::Kind::UDP};
  std::unique_ptr<backends::Backend> backend;

  /**
   * The states: one per type, plain memory while no kernel-side routine names the type; the first that does offloads
   * it into its map. The programs the dispatcher holds keep their own reference to a map (libbpf duplicates the
   * descriptor), so the order against the dispatcher does not matter. A handle the user holds keeps the memory alive
   * past the instance.
   */
  struct StateSlot {
    std::type_index type;
    std::shared_ptr<mem::StateMemory> memory;
    xdp::StateMap map;
  };

  std::vector<StateSlot> states;

  /**
   * The instance's loop: the routine table, the timers, the posted work, the wake descriptor. Constructed without a
   * backend; given the one `choose_backend` constructs.
   */
  runtime::Loop loop{nullptr};

  /** The register engine, constructed on first use (\see engine). Declared after the loop, so it is destroyed before
   * the table and the timers it uses. */
  std::unique_ptr<registers::Engine> register_engine;
  Options options;

  /** The system configuration in force: Options::system, then the last config_options. */
  system::SystemConfiguration configuration;
  bool ran{false};

  Impl(const std::string &interface, const Options &options)
      : cluster(std::string(interface)), options(options), configuration(options.system) {}

  /** The options a backend is built with and the record's hooks read, the arena's geometry among them. */
  [[nodiscard]] backends::BackendOptions backend_options() const {
    return {.arena = options.arena,
            .udp_socket_buffer = options.udp_socket_buffer,
            .afxdp_umem_frames = options.afxdp_umem_frames,
            .rdma_multicast = options.rdma_multicast,
            .udp_multicast_group = options.udp_multicast_group,
            .queue =
                configuration.queues.empty() ? std::nullopt : std::optional<unsigned>{configuration.queues.front()},
            .queues = configuration.queues,
            .power_level = configuration.power_level};
  }

  /** The register engine, constructed on the first call. */
  registers::Engine &engine() {
    if (!register_engine) {
      register_engine = std::make_unique<registers::Engine>(backend.get(), cluster, loop);
    }
    return *register_engine;
  }

  /**
   * Probe the interface's XDP support, once and only when a decision needs it: the AF_XDP candidacy at init, the
   * dispatcher, the kernel-side routines. \see xdp::probe_support
   */
  void ensure_xdp_probed() {
    system::NetworkInterface &interface = cluster.local().interface();
    if (!interface.xdp_probed()) {
      interface.set_xdp_support(xdp::probe_support(interface.ifindex()));
    }
  }

  /**
   * The interface's dispatcher, probed and attached on the first call. Here rather than on the facade: the backends
   * and the offload keep a function that calls it later. A `Commpass` is moved (out of `init`, into an `optional`)
   * while its `Impl` stays put, so a lambda capturing the facade would dangle.
   */
  xdp::Dispatcher &dispatcher_ref() {
    if (dispatcher == nullptr) {
      ensure_xdp_probed();
      const system::NetworkInterface &interface = cluster.local().interface();
      dispatcher = xdp::Dispatcher::shared(interface.ifindex(), interface.xdp_support());
    }
    return *dispatcher;
  }

  [[nodiscard]] StateSlot *state_for(std::type_index type) noexcept {
    const auto it = std::ranges::find(states, type, &StateSlot::type);
    return it == states.end() ? nullptr : &*it;
  }

  [[nodiscard]] const StateSlot *state_for(std::type_index type) const noexcept {
    const auto it = std::ranges::find(states, type, &StateSlot::type);
    return it == states.end() ? nullptr : &*it;
  }

  /** What a kernel-side routine binds: the state's map descriptor and the object's size, or (-1, 0) for a routine that
   * reads no state. */
  struct StateBinding {
    int fd{-1};
    std::size_t size{0};
  };

  /**
   * The binding of the state `type` names, offloaded by this call if it was still plain: the map created, the bytes
   * moved under the same address. An empty binding when the routine names no state.
   * \throws `LogicError` (`bad-argument`) when no state of the type was created.
   */
  StateBinding offloaded_state_binding(std::optional<std::type_index> type) {
    if (!type.has_value()) {
      return {};
    }
    StateSlot *slot = state_for(*type);
    if (slot == nullptr) {
      throw LogicError(
          ErrorCode::BAD_ARGUMENT,
          fmt::format("no state of type {}: create_state<T>() before the kernel-side routine that reads it",
                      type->name()));
    }

    // The first routine that names the state offloads it.
    if (slot->map.fd() < 0) {
      slot->map.create(slot->memory->object_size());
      try {
        slot->memory->remap_onto(slot->map.fd());
      } catch (...) {
        slot->map.reset();  // the state stays plain; the routine is not registered
        throw;
      }
    }

    return {.fd = slot->map.fd(), .size = slot->memory->object_size()};
  }

  /**
   * The specification the offload installs, with the fields every kind shares; the quorum's and the timeout's own
   * fields are set by their registration.
   */
  static backends::RoutineSpec routine_spec(backends::RoutineSpec::Kind kind, std::uint16_t tag,
                                            std::size_t packet_size, const StateBinding &state,
                                            const meta::Condition &condition, const meta::Updates &updates,
                                            meta::ReceiveAction action) {
    return backends::RoutineSpec{.kind = kind,
                                 .tag = tag,
                                 .packet_bytes = packet_size,
                                 .state_fd = state.fd,
                                 .state_bytes = state.size,
                                 .condition = &condition,
                                 .updates = &updates,
                                 .action = action,
                                 .min_quorum = 0,
                                 .key = nullptr,
                                 .rounds = 0,
                                 .timeout_ns = 0,
                                 .expiry_updates = nullptr};
  }
};

Commpass::Commpass(Commpass &&) noexcept = default;
Commpass &Commpass::operator=(Commpass &&) noexcept = default;
Commpass::~Commpass() = default;

namespace {
/**
 * Sends the output of libbpf to the logger at DEBUG, so that a rejected XDP program shows the verifier's words in the
 * log beside the library's own error. Every libbpf level maps to DEBUG: the warnings of libbpf describe what the
 * library then turns into its own typed error.
 */
int libbpf_to_logger(enum libbpf_print_level /*level*/, const char *format, va_list args) {
  std::array<char, 1024> line{};
  const int n = std::vsnprintf(line.data(), line.size(), format, args);
  if (n <= 0) {
    return 0;
  }

  std::string_view text(line.data(), std::min(static_cast<std::size_t>(n), line.size() - 1));
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
    text.remove_suffix(1);  // the logger adds its own newline
  }
  Logger::get().debug("libbpf: {}", text);
  return n;
}
}  // namespace

void Commpass::global_setup() {
  // Under `call_once`: several instances may call `init`, from several threads.
  static std::once_flag once;
  std::call_once(once, [] { libbpf_set_print(&libbpf_to_logger); });
}

Commpass &Commpass::choose_backend(std::optional<backends::Kind> wanted) {
  if (m_impl->register_engine) {
    // The register engine holds the backend it was built with: the backend is chosen once, by the constructor,
    // before any register.
    throw LogicError(ErrorCode::INTERNAL,
                     "choose_backend after create_register: the registers' engine holds the backend chosen first");
  }

  const backends::Registry &registry = backends::Registry::builtin();
  m_impl->kind = registry.choose(local_system(), m_impl->cluster.remotes(), wanted);
  Logger::get().info("Using backend: {}", backends::to_string(m_impl->kind));

  m_impl->backend = registry.make(m_impl->kind,
                                  backends::BackendContext{.cluster = m_impl->cluster,
                                                           .interface = local_system().interface(),
                                                           .dispatcher = [impl = m_impl.get()] -> xdp::Dispatcher & {
                                                             return impl->dispatcher_ref();
                                                           },
                                                           .options = m_impl->backend_options()});
  m_impl->loop.set_backend(m_impl->backend.get());
  return *this;
}

Commpass::Commpass(const std::string &default_interface, const RemoteNodesList &remote_nodes, const Options &options) {
  // The level comes first, before the interfaces are described and before the single-node return, so that a single
  // node gets it too.
  Logger::get().set_level(options.log_level);

  // The group's address is checked before anything is built, on a single node too: a wrong option is refused
  // wherever it is given.
  if (options.udp_multicast_group.has_value() && !options.udp_multicast_group->is_multicast()) {
    throw ConfigError(ErrorCode::UDP_MULTICAST_GROUP,
                      fmt::format("udp_multicast_group {} is not a multicast address (224.0.0.0/4)",
                                  options.udp_multicast_group->to_string()));
  }

  m_impl = std::make_unique<Impl>(default_interface, options);

  // A queue the NIC lacks is refused here, before any backend binds it. The list may name several. The AF_XDP backend
  // resolves it into its queue set (one queue with steering, every queue without) and throws `ConfigError` (`queues`)
  // for any other list.
  if (!options.system.queues.empty()) {
    try {
      const unsigned count = m_impl->cluster.local().interface().rx_queue_count();
      for (const unsigned queue : options.system.queues) {
        if (count > 0 && queue >= count) {
          throw ConfigError(ErrorCode::QUEUES,
                            fmt::format("queue {} is not on {} ({} RX queue(s))", queue, default_interface, count));
        }
      }
    } catch (const EnvironmentError &e) {  // a NIC without channel information: the backend finds out
      Logger::get().debug("the RX queue count of {} is unknown ({}): the queues {} are not checked", default_interface,
                          e.what(), fmt::join(options.system.queues, ","));
    }
  }

  m_impl->loop.set_grace(options.balanced_grace);
  system::Cluster &cluster = m_impl->cluster;

  // The role and the port are recorded before the single-node return and before discovery, whose record carries
  // them. A single-node instance still reports its role locally: the register engine reads it to size the replica
  // set.
  cluster.local().set_role(options.role).set_port(options.port);

  // `discovery::exchange` is run by the RDMA backend's setup, which is handed the cluster and never sees the options,
  // so the bootstrap budget lives on the cluster. It is set before discovery, so a round that runs during init is
  // bounded.
  cluster.set_bootstrap_timeout(options.bootstrap_timeout);

  if (remote_nodes.empty()) {
    return;
  }

  // The XDP probe attaches and detaches a trivial program. That needs root, or CAP_NET_ADMIN with CAP_BPF or
  // CAP_SYS_ADMIN (\see xdp::may_attach). The probe runs only when a decision needs it. Here that is when AF_XDP is a
  // candidate: asked for, or automatic on a process that may attach. It runs before discovery, so the record carries
  // the result. A process without the privilege runs over UDP or RDMA and says so at INFO. Later, the registration of
  // a kernel-side routine or a request for the dispatcher runs the probe. A single node without kernel-side routines
  // never probes, nor does a program that asks for UDP or RDMA and registers none: neither needs root.
  if (options.backend == backends::Kind::AFXDP) {
    m_impl->ensure_xdp_probed();
  } else if (!options.backend.has_value()) {
    if (xdp::may_attach()) {
      m_impl->ensure_xdp_probed();
    } else {
      Logger::get().info(
          "No privilege to attach XDP programs: AF_XDP is not a candidate for this process (UDP or RDMA will be chosen)");
    }
  }

  // A peer-list entry is a `(name, ip[:port])` pair. The entry naming this process is the one whose (ip, port) tuple
  // is this process's. With two processes on one host, the bound port is the only thing that tells them apart.
  // \see system::resolve_peer_list
  const std::vector<system::Peer> peers =
      system::resolve_peer_list(remote_nodes, {local_system().interface().default_ip(), local_system().port()});

  // Every node computes the same positions from the same list, before discovery: a record then lands at its
  // endpoint's position.
  cluster.assign_positions(peers);
  for (const system::Peer &peer : peers) {
    if (peer.is_self) {
      local_system().set_name(peer.name);
    }
  }

  discovery::discover(cluster, peers, options.bootstrap_timeout,
                      backends::Registry::builtin().capability_hooks(m_impl->backend_options()));
  choose_backend(options.backend);
}

Commpass Commpass::init(const std::string &default_interface, const RemoteNodesList &remote_nodes,
                        const Options &options) {
  global_setup();

  // This check runs before any privileged work (no NIC probe, no socket, no XDP program), while the peer list is
  // still in view. A backend that `Options::backend` names and that serves one process per host
  // (`Entry::one_process_per_host`) is refused when the list puts two processes on one host. The registry's refusal
  // after discovery names the kind alone, so the flag's reason is said here. No built-in backend sets the flag. AF_XDP
  // serves one process per queue set, and the registry refuses an incompatible pair after discovery
  // (`backend-unavailable`, the reason at WARNING). A plug-in that owns its interface sets it.
  // \see backends::Registry::usable
  if (options.backend.has_value()) {
    const backends::Entry &entry = backends::Registry::builtin().entry(*options.backend);
    if (entry.one_process_per_host && system::has_colocated_peers(remote_nodes)) {
      throw ConfigError(
          ErrorCode::ONE_PROCESS_PER_HOST,
          fmt::format("{} supports one process per host: the socket owns the interface queue", entry.name));
    }
  }

  // Port 0 is not an identity. `bind(2)` would give the process a kernel-assigned ephemeral port while its discovery
  // record still advertised 0, which the peers clamp to DEFAULT_PORT. Their check of the record's port against the
  // datagram's source port would then drop every record of this process. The cluster would hang in discovery with
  // nothing in the log at the default level. A peer-list entry's `:0` is refused by the same rule.
  // \see system::parse_endpoint
  if (options.port == 0) {
    throw ConfigError(ErrorCode::INVALID_OPTION, "invalid Options::port 0: expected a port in 1-65535");
  }

  // From here the table's ids are what this node's record carries: a backend registered later would be one its
  // peers never heard of.
  backends::Registry::builtin().seal();
  return Commpass(default_interface, remote_nodes, options);
}

system::LocalSystem &Commpass::local_system() noexcept {
  return m_impl->cluster.local();
}

const system::LocalSystem &Commpass::local_system() const noexcept {
  return m_impl->cluster.local();
}

system::Cluster &Commpass::cluster() noexcept {
  return m_impl->cluster;
}

const system::Cluster &Commpass::cluster() const noexcept {
  return m_impl->cluster;
}

backends::Backend &Commpass::backend() {
  if (!m_impl->backend) [[unlikely]] {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED, "Backend not initialized");
  }
  return *m_impl->backend;
}

const backends::Backend &Commpass::backend() const {
  if (!m_impl->backend) [[unlikely]] {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED, "Backend not initialized");
  }
  return *m_impl->backend;
}

backends::Kind Commpass::backend_kind() const noexcept {
  return m_impl->kind;
}

std::size_t Commpass::cluster_size() const noexcept {
  return m_impl->cluster.size();
}

backends::RemoteMemory &Commpass::remote_memory() {
  backends::RemoteMemory *memory = backend().remote_memory();
  if (memory == nullptr) [[unlikely]] {
    throw ConfigError(
        ErrorCode::PLANE_UNSUPPORTED,
        fmt::format("the {} backend has no remote memory (passive slots)", backends::to_string(m_impl->kind)));
  }
  return *memory;
}

backends::OneSided &Commpass::one_sided() {
  backends::OneSided *plane = backend().one_sided();
  if (plane == nullptr) [[unlikely]] {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED,
                      fmt::format("the {} backend has no one-sided plane", backends::to_string(m_impl->kind)));
  }
  return *plane;
}

bool Commpass::one_sided_supported() {
  return m_impl->engine().one_sided_supported();
}

std::size_t Commpass::one_sided_words_left() {
  return m_impl->engine().one_sided_words_left();
}

xdp::Dispatcher &Commpass::xdp_dispatcher() {
  return m_impl->dispatcher_ref();
}

bool Commpass::is_kernel_action_supported() {
  // The cheap facts are read first: the probe is an attach and a detach on the NIC, never run for a result that is
  // false regardless.
  if (!local_system().is_xdp_supported() || offload_plane() == nullptr) {
    return false;
  }

  m_impl->ensure_xdp_probed();
  return local_system().interface().xdp_support() != system::XdpSupport::NONE;
}

std::shared_ptr<void> Commpass::allocate_state(std::type_index type, std::size_t object_size) {
  if (m_impl->state_for(type) != nullptr) {
    throw LogicError(ErrorCode::BAD_ARGUMENT,
                     fmt::format("a state of type {} exists: one create_state<T> per type", type.name()));
  }

  const auto memory = std::make_shared<mem::StateMemory>(object_size);
  m_impl->states.push_back(Impl::StateSlot{.type = type, .memory = memory, .map = {}});
  // The handle's owner is the memory, its pointer the object's address.
  return std::shared_ptr<void>(memory, memory->address());
}

void Commpass::arm_state(std::type_index type, void (*destroy)(void *)) noexcept {
  if (const Impl::StateSlot *slot = m_impl->state_for(type); slot != nullptr) {
    slot->memory->arm(destroy);
  }
}

void Commpass::discard_state(std::type_index type) noexcept {
  std::erase_if(m_impl->states, [&type](const Impl::StateSlot &slot) { return slot.type == type; });
}

int Commpass::state_map_fd(std::type_index type) const noexcept {
  const Impl::StateSlot *slot = m_impl->state_for(type);
  return slot == nullptr ? -1 : slot->map.fd();
}

std::size_t Commpass::state_mapped_size(std::type_index type) const noexcept {
  const Impl::StateSlot *slot = m_impl->state_for(type);
  return slot == nullptr ? 0 : slot->memory->mapped_size();
}

namespace {
/**
 * Refuses a kernel-side routine where none can run. A process attaches an XDP program only with CAP_NET_ADMIN and one
 * of CAP_BPF and CAP_SYS_ADMIN (\see xdp::may_attach). A backend or an interface without the plane cannot host one.
 * \throws `ConfigError` (`plane-unsupported`) when the process lacks the privilege, or the backend or the interface
 * lacks the plane; the message names which.
 */
void require_kernel_side(Commpass &instance) {
  if (!instance.is_kernel_action_supported()) [[unlikely]] {
    if (!xdp::may_attach()) {
      throw ConfigError(
          ErrorCode::PLANE_UNSUPPORTED,
          "Kernel-side routines attach XDP programs: this process lacks CAP_NET_ADMIN with CAP_BPF or CAP_SYS_ADMIN (run as root, or without kernel-side routines)");
    }
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED,
                      "Kernel-side routines are not supported on the current backend or interface");
  }
}

/**
 * The one State type a kernel-side routine reads, across its condition and its updates (each already one type at
 * most); nullopt when none names a state.
 * \throws `LogicError` (`bad-argument`) when the parts name two State types.
 */
std::optional<std::type_index> single_state_type(std::initializer_list<std::optional<std::type_index>> parts) {
  std::optional<std::type_index> found;
  for (const std::optional<std::type_index> &part : parts) {
    if (!part.has_value()) {
      continue;
    }
    if (found.has_value() && *found != *part) {
      throw LogicError(ErrorCode::BAD_ARGUMENT,
                       "a kernel-side routine reads one state: its condition and updates name two State types");
    }
    found = part;
  }
  return found;
}

/**
 * Runs `install`. When the store misses on a node without clang (`compiler-missing`), the refusal is rethrown naming
 * the kernel-side routine and its user-space twin, which needs no compiler. Every other refusal passes as it is.
 */
template<typename Install>
auto install_or_name_twin(const char *kernel, const char *twin, Install &&install) {
  try {
    return install();
  } catch (const ConfigError &e) {
    if (e.code() != ErrorCode::COMPILER_MISSING) {
      throw;
    }
    throw ConfigError(ErrorCode::COMPILER_MISSING,
                      fmt::format("{}: {}; the user-space twin {} needs no compiler", kernel, e.what(), twin));
  }
}
}  // namespace

backends::Offload *Commpass::offload_plane() {
  if (m_impl->backend) {
    return m_impl->backend->offload();
  }

  // A single node has no backend by design: the facade holds the XDP offload over the interface's dispatcher itself,
  // built on the first call.
  if (!m_impl->offload) {
    m_impl->offload = backends::make_xdp_offload(
        [impl = m_impl.get()] -> xdp::Dispatcher & { return impl->dispatcher_ref(); }, m_impl->cluster);
  }
  return m_impl->offload.get();
}

backends::OffloadHandle Commpass::register_kernel_receive(std::size_t packet_size, std::uint16_t tag,
                                                          const meta::Condition &condition,
                                                          const meta::Updates &updates, meta::ReceiveAction action) {
  require_kernel_side(*this);
  const Impl::StateBinding state =
      m_impl->offloaded_state_binding(single_state_type({condition.state_type(), updates.state_type()}));
  const backends::RoutineSpec spec =
      Impl::routine_spec(backends::RoutineSpec::Kind::RECEIVE, tag, packet_size, state, condition, updates, action);
  const bool ack = action == meta::ReceiveAction::RETX;
  return install_or_name_twin(ack ? "receive_kernel with RETX (ack_kernel)" : "receive_kernel",
                              ack ? "receive with RETX (ack)" : "receive",
                              [&] { return offload_plane()->install(spec); });
}

xdp::QuorumHandle Commpass::register_kernel_quorum(std::size_t min_quorum, std::size_t packet_size, std::uint16_t tag,
                                                   const meta::Condition &condition, const meta::Updates &updates,
                                                   const meta::Expression &key, std::size_t rounds) {
  require_kernel_side(*this);
  const Impl::StateBinding state = m_impl->offloaded_state_binding(
      single_state_type({condition.state_type(), updates.state_type(), key.state_type()}));
  backends::RoutineSpec spec = Impl::routine_spec(backends::RoutineSpec::Kind::QUORUM, tag, packet_size, state,
                                                  condition, updates, meta::ReceiveAction::DROP);
  spec.min_quorum = min_quorum;
  spec.key = &key;
  spec.rounds = rounds;
  return install_or_name_twin("quorum_kernel", "quorum", [&] { return offload_plane()->install_quorum(spec); });
}

backends::OffloadHandle Commpass::register_kernel_timeout(std::uint64_t timeout_ns, std::size_t packet_size,
                                                          std::uint16_t tag, const meta::Condition &condition,
                                                          const meta::Updates &expiry_updates,
                                                          const meta::Updates &packet_updates,
                                                          meta::ReceiveAction action) {
  require_kernel_side(*this);

  // The timer callback has no packet: an expiry update that names a payload field is refused by the fields the
  // update recorded, not by its text.
  if (expiry_updates.names_packet()) {
    throw ConfigError(
        ErrorCode::KERNEL_ROUTINE_SHAPE,
        "timeout_kernel expiry updates cannot reference packet fields (the timer callback has no packet)");
  }

  const Impl::StateBinding state = m_impl->offloaded_state_binding(
      single_state_type({condition.state_type(), expiry_updates.state_type(), packet_updates.state_type()}));
  backends::RoutineSpec spec = Impl::routine_spec(backends::RoutineSpec::Kind::TIMEOUT, tag, packet_size, state,
                                                  condition, packet_updates, action);
  spec.timeout_ns = timeout_ns;
  spec.expiry_updates = &expiry_updates;
  return install_or_name_twin("timeout_kernel", "timeout", [&] { return offload_plane()->install(spec); });
}

RoutineTable &Commpass::routines() {
  return m_impl->loop.routines();
}

async::Duration Commpass::grace() const noexcept {
  return m_impl->loop.grace();
}

async::TimerHandle Commpass::add_cron(async::Duration interval, async::Policy policy, std::function<void()> body) {
  return m_impl->loop.cron(interval, policy, std::move(body));
}

async::TimerHandle Commpass::add_timeout(async::Duration duration, async::Policy policy, std::function<void()> body) {
  return m_impl->loop.timeout(duration, policy, std::move(body));
}

registers::Engine &Commpass::register_engine() {
  return m_impl->engine();
}

bool Commpass::step(std::optional<async::Duration> timeout) {
  return m_impl->loop.step(timeout);
}

void Commpass::post(std::function<void()> task) {
  m_impl->loop.post(std::move(task));
}

Commpass &Commpass::config_options(const system::SystemConfiguration &configuration) {
  if (m_impl->ran) {
    throw LogicError(
        ErrorCode::CONFIG_AFTER_RUN,
        "config_options after run(): the configuration is applied in run()'s prologue (call it between init and run)");
  }

  if (configuration.queues != m_impl->configuration.queues) {
    throw ConfigError(
        ErrorCode::QUEUES,
        "queues is fixed at init (the backend bound its queue there): give config_options the queues init had");
  }

  m_impl->configuration = configuration;
  return *this;
}

const system::SystemConfiguration &Commpass::system_configuration() const noexcept {
  return m_impl->configuration;
}

namespace {
/**
 * Logs the conditions the backend met and survived when it is destroyed. `run()` holds one, so the line is logged
 * however `run()` leaves: a return after `stop()`, or an exception out of the loop. On the throwing path the counters
 * say what the loop met before the condition it did not survive. The line is a warning when a send was dropped, a
 * completion or a receive failed, a peer was marked unreachable or a slot is still held. A wake-up refused or sent
 * and a release off the loop thread make it a warning too. It is a debug line otherwise. A single node has no backend
 * and logs nothing.
 */
struct LogStatsAtExit {
  const backends::Backend *backend;

  ~LogStatsAtExit() {
    if (backend == nullptr) {
      return;
    }
    const backends::Backend::Stats &stats = backend->stats();

    // At WARNING, the process's default level: a dropped send or a failed completion is a condition a run's log must
    // show. A line at INFO sits below the default level and would not show.
    if (stats.send_drops != 0 || stats.send_errors != 0 || stats.receive_errors != 0 || stats.unreachable_marks != 0
        || stats.tx_wakeups_refused != 0 || stats.rx_wakeups != 0 || stats.leaked_releases != 0
        || backend->held_slots() != 0) {
      Logger::get().warning(
          "backend: {} send(s) dropped, {} send completion(s) failed, {} receive error(s), {} peer(s) marked unreachable, {} TX wake-up(s) refused (retried at the next poll), {} fill ring wake-up(s) sent, {} slot(s) still held, {} release(s) off the loop thread (not honoured)",
          stats.send_drops, stats.send_errors, stats.receive_errors, stats.unreachable_marks, stats.tx_wakeups_refused,
          stats.rx_wakeups, backend->held_slots(), stats.leaked_releases);
    } else {
      Logger::get().debug(
          "backend: no send dropped, no completion failed, no receive error; {} straggler(s), {} foreign datagram(s)",
          stats.stragglers, stats.foreign);
    }
  }
};
}  // namespace

void Commpass::run() {
  // The prologue runs once per instance, whole or not at all. It builds and applies the placement from the
  // configuration in force (the isolation hold's refusal is here), places the interrupts, holds the power state, then
  // sets the loop's wait floor. A refusal undoes what was applied before it is rethrown, and the instance stays
  // reconfigurable. A later run() places nothing twice.
  if (!m_impl->ran) {
    try {
      m_impl->placement.emplace(m_impl->configuration,
                                system::Topology::read("/sys", m_impl->cluster.local().interface().name()));
      m_impl->placement->apply();

      // The queue's vector is placed only when the configuration names exactly one queue.
      const system::NetworkInterface &nic = m_impl->cluster.local().interface();
      system::place_interrupts(
          system::InterruptPlan{.level = m_impl->placement->level(),
                                .cores = m_impl->placement->cores(),
                                .kept_free = m_impl->placement->kept_free(),
                                .total_cores = m_impl->placement->topology().cores,
                                .queue = m_impl->configuration.queues.size() == 1
                                    ? std::optional<unsigned>{m_impl->configuration.queues.front()}
                                    : std::nullopt,
                                .spins = m_impl->configuration.power_level == async::Policy::HIGH_THROUGHPUT},
          nic.name(), nic.driver(), m_impl->irq_holds);

      if (m_impl->configuration.power_level == async::Policy::HIGH_THROUGHPUT) {
        // Sets the governor of the instance's cores and holds the host's latency request.
        m_impl->power_hold.emplace(m_impl->placement->cores());
      }
    } catch (...) {
      m_impl->power_hold.reset();
      m_impl->irq_holds.clear();
      m_impl->placement.reset();  // the destructors restore what was applied; nothing is held
      throw;
    }

    m_impl->ran = true;
    m_impl->loop.set_power_level(m_impl->configuration.power_level);
  }

  // Logged however run() leaves, by a return or by an exception.
  const LogStatsAtExit log_stats{m_impl->backend.get()};

  m_impl->loop.run();
}

void Commpass::stop() noexcept {
  if (m_impl) {
    m_impl->loop.stop();  // a moved-from instance has nothing to stop
  }
}

}  // namespace commpass
