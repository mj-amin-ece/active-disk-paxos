#pragma once

#include "backends/backend.h"
#include "system/cluster.h"
#include "system/record.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

/*
 * The backend registry (layer 7, backends): the table of the kinds a program can run on, in the priority order
 * `choose` walks. Each entry has its name, its support probe, its addressability rule, its factory and its
 * capability hooks for the discovery record. The facade asks it which kind every node supports and builds the
 * backend through it; the discovery record carries each kind's capability blob through its hooks. `builtin()` is
 * the shipped table (RDMA, AF_XDP, UDP); a program may build its own.
 */

namespace commpass::xdp {
class Dispatcher;
}  // namespace commpass::xdp

namespace commpass::backends {

/** What a backend is built from. The facade fills it once per instance; a backend reads what it needs. */
struct BackendContext {
  system::Cluster &cluster;
  system::NetworkInterface &interface;

  /** The interface's one XDP program, attached on the first call: the AF_XDP backend's redirect, and the offload the
   * UDP and AF_XDP backends lend (`Backend::offload`). */
  std::function<xdp::Dispatcher &()> dispatcher;
  BackendOptions options;
};

/** One registered backend: its identity, its probes and its factory. */
struct Entry {
  Kind kind;
  std::string_view name;  ///< to_string(kind): what the logs and the records print

  /** The kind addresses one process per host, checked on the peer list before anything is built: a plug-in's rule.
   * AF_XDP's is one process per queue set, decided from the records by `addressable`. */
  bool one_process_per_host;

  /** Whether this host, or this record of a remote, supports the kind. */
  bool (*supported)(const system::System &);

  /** Whether a cluster whose every node supports the kind can use it (AF_XDP: one process per queue set, from the
   * records; any port). */
  bool (*addressable)(const system::System &local, std::span<const system::RemoteSystem> remotes);
  std::unique_ptr<Backend> (*make)(const BackendContext &);

  /** The kind's capability blob of the discovery record, from the local node and the options the backend will be built
   * with (null: none; RDMA writes `options.arena`). */
  std::vector<std::uint8_t> (*capabilities)(const system::LocalSystem &, const BackendOptions &){nullptr};

  /** Read the blob into a remote. Null: none.
   * \throws `ConfigError` (`peer-record`) when the blob is malformed. */
  void (*parse_capabilities)(system::RemoteSystem &, std::span<const std::uint8_t>){nullptr};
};

/**
 * The table the facade selects and constructs backends through, one entry per name. The order of registration is the
 * priority order of `choose`. `builtin()` is the process table: the three shipped backends, then whatever the
 * program adds before its first `Commpass::init`. The init seals the table, since from then on the record's ids are
 * on the wire. A program may also build a table of its own.
 */
class Registry {
 private:
  std::vector<Entry> m_entries;

  /** Atomic: two instances initialising at once both seal the process table. */
  std::atomic<bool> m_sealed{false};

 public:
  /**
   * Enter `entry` into the table.
   * \throws `LogicError` (`bad-argument`) when the entry is refused, for one of four reasons.
   * - The table is sealed (`seal()`).
   * - The entry lacks its name or one of its three hooks.
   * - Its name does not hash to its kind (an entry copied under a new name).
   * - Its id is already registered (a program registering a backend twice); the refusal names both entries, the one
   *   rule that keeps a mixed cluster from mis-selecting.
   */
  void add(Entry entry);

  /** The entry registered for `kind`. \throws `ConfigError` (`unknown-backend`) when nothing is registered for it. */
  [[nodiscard]] const Entry &entry(Kind kind) const;

  /** The kind registered under `name` (the registered spelling: "AF_XDP", not "afxdp"), or nullopt. */
  [[nodiscard]] std::optional<Kind> find(std::string_view name) const noexcept;

  /** No `add` after this: the facade's init calls it once the record's ids are what the cluster exchanges. */
  void seal() noexcept { m_sealed.store(true, std::memory_order_release); }

  /** Whether an init sealed the table (an `add` is refused from then on). */
  [[nodiscard]] bool sealed() const noexcept { return m_sealed.load(std::memory_order_acquire); }

  /** The entries in registration order, which is `choose`'s priority order. */
  [[nodiscard]] std::span<const Entry> entries() const noexcept { return m_entries; }

  /** Whether `system` (this host, or the record of a remote) supports `kind`: the entry's probe.
   * \throws `ConfigError` (`unknown-backend`) when nothing is registered for `kind`, as `entry`. */
  [[nodiscard]] bool supported(Kind kind, const system::System &system) const;

  /** Every node supports it and the cluster can address it. */
  [[nodiscard]] bool usable(Kind kind, const system::System &local,
                            std::span<const system::RemoteSystem> remotes) const;

  /**
   * `wanted` if it is usable, else the first usable kind in registration order.
   * \throws `ConfigError` (`backend-unavailable`) when `wanted` is not usable; the message names the registered
   *         backends. Also when no kind is usable, which cannot happen while UDP is registered.
   */
  [[nodiscard]] Kind choose(const system::System &local, std::span<const system::RemoteSystem> remotes,
                            std::optional<Kind> wanted) const;

  /** Build the backend of `kind` through its entry's factory. Whatever the backend's constructor throws propagates.
   * \throws `ConfigError` (`unknown-backend`) when nothing is registered for `kind`, as `entry`. */
  [[nodiscard]] std::unique_ptr<Backend> make(Kind kind, const BackendContext &context) const;

  /** One `system::CapabilityHook` per entry, in registration order: what `DiscoveryRecord::of` and `to_remote` take.
   * Each closes over `options`, which the entry's `capabilities` reads. */
  [[nodiscard]] std::vector<system::CapabilityHook> capability_hooks(const BackendOptions &options) const;

  /** The process table: the three shipped backends in the order RDMA, AF_XDP, UDP, then the program's (`add` before the
   * first init). */
  static Registry &builtin();
};

/** Enter the shipped backends into `registry` (the library is a static archive: self-registration would be dropped by
 * the linker). */
void register_builtin_backends(Registry &registry);

/**
 * The XDP offload over the interface's dispatcher (`backends/xdp_offload.h`), for the facade's single node, which
 * has no backend to lend one. Declared here, the one layer-7 header the facade includes beside the contract.
 */
[[nodiscard]] std::unique_ptr<Offload> make_xdp_offload(std::function<xdp::Dispatcher &()> dispatcher,
                                                        system::Cluster &cluster);

}  // namespace commpass::backends
