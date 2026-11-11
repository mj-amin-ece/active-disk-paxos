#include "backends/registry.h"

#include "backends/afxdp/backend.h"
#include "backends/rdma/backend.h"
#include "backends/udp/backend.h"
#include "utils/error.h"

#include <fmt/format.h>
#include <string_view>

/*
 * The backend registry's table (layer 7, backends): the entries' checks at registration, the lookups by kind, the
 * usability rule, the choice in priority order and the shipped table. A kind is usable when every node supports it
 * and the cluster can address it. The facade calls `choose` once per instance and `make` for the kind chosen.
 */

namespace commpass::backends {

namespace {
/** The first part an entry lacks, as `add`'s refusal names it; empty when the entry is complete. The two capability
 * hooks may be null: a kind with nothing to put in the record. */
std::string_view missing_part_of(const Entry &entry) noexcept {
  if (entry.name.empty()) {
    return "no name";
  }
  if (entry.supported == nullptr) {
    return "no supported probe";
  }
  if (entry.addressable == nullptr) {
    return "no addressable rule";
  }
  if (entry.make == nullptr) {
    return "no factory";
  }
  return "";
}
}  // namespace

void Registry::add(Entry entry) {
  if (sealed()) {
    throw LogicError(
        ErrorCode::BAD_ARGUMENT,
        fmt::format(
            "the backend table is sealed: {} must be registered before the first Commpass::init (its id is what the cluster exchanges)",
            entry.name));
  }

  // An entry with a null hook would be called by `usable` or `make` later: it is refused here, and the message names
  // the missing part.
  if (const std::string_view missing = missing_part_of(entry); !missing.empty()) {
    throw LogicError(ErrorCode::BAD_ARGUMENT,
                     fmt::format("the entry for backend {} is incomplete: {}",
                                 entry.name.empty() ? to_string(entry.kind) : std::string(entry.name), missing));
  }

  // The name is the contract: an entry copied under a new name, or two names on one id, would let a mixed cluster
  // select different backends.
  if (Kind(entry.name) != entry.kind) {
    throw LogicError(
        ErrorCode::BAD_ARGUMENT,
        fmt::format("the entry named {} declares the kind {} (kind#{:08x}), which is not its name's hash (kind#{:08x})",
                    entry.name, to_string(entry.kind), entry.kind.id, Kind(entry.name).id));
  }
  for (const Entry &existing : m_entries) {
    if (existing.kind == entry.kind) {
      throw LogicError(
          ErrorCode::BAD_ARGUMENT,
          fmt::format("a backend is already registered under {} (kind#{:08x}): the entry named {} would share its id",
                      existing.name, existing.kind.id, entry.name));
    }
  }

  m_entries.push_back(entry);
}

const Entry &Registry::entry(Kind kind) const {
  for (const Entry &existing : m_entries) {
    if (existing.kind == kind) {
      return existing;
    }
  }
  throw ConfigError(ErrorCode::UNKNOWN_BACKEND, fmt::format("no backend is registered for kind {}", to_string(kind)));
}

std::optional<Kind> Registry::find(std::string_view name) const noexcept {
  for (const Entry &existing : m_entries) {
    if (existing.name == name) {
      return existing.kind;
    }
  }
  return std::nullopt;
}

std::string to_string(Kind kind) {
  for (const Entry &existing : Registry::builtin().entries()) {
    if (existing.kind == kind) {
      return std::string(existing.name);
    }
  }
  return fmt::format("kind#{:08x}", kind.id);
}

bool Registry::supported(Kind kind, const system::System &system) const {
  return entry(kind).supported(system);
}

bool Registry::usable(Kind kind, const system::System &local, std::span<const system::RemoteSystem> remotes) const {
  const Entry &found = entry(kind);
  if (!found.supported(local)) {
    return false;
  }
  for (const system::RemoteSystem &remote : remotes) {
    if (!found.supported(remote)) {
      return false;
    }
  }
  return found.addressable(local, remotes);
}

Kind Registry::choose(const system::System &local, std::span<const system::RemoteSystem> remotes,
                      std::optional<Kind> wanted) const {
  if (wanted.has_value()) {
    if (!usable(*wanted, local, remotes)) {
      std::string names;
      for (const Entry &registered : m_entries) {
        names += names.empty() ? std::string(registered.name) : ", " + std::string(registered.name);
      }
      throw ConfigError(
          ErrorCode::BACKEND_UNAVAILABLE,
          fmt::format(
              "The {} backend is not usable by every node of the cluster (the registered backends: {}). Leave Options::backend unset to let commpass choose the best one.",
              to_string(*wanted), names));
    }
    return *wanted;
  }

  for (const Entry &candidate : m_entries) {
    if (usable(candidate.kind, local, remotes)) {
      return candidate.kind;
    }
  }

  // Unreachable while UDP is registered: every node supports it.
  throw ConfigError(ErrorCode::BACKEND_UNAVAILABLE, "No backend is usable by every node of the cluster");
}

std::unique_ptr<Backend> Registry::make(Kind kind, const BackendContext &context) const {
  return entry(kind).make(context);
}

std::vector<system::CapabilityHook> Registry::capability_hooks(const BackendOptions &options) const {
  std::vector<system::CapabilityHook> hooks;
  hooks.reserve(m_entries.size());
  for (const Entry &registered : m_entries) {
    std::function<std::vector<std::uint8_t>(const system::LocalSystem &)> write;
    if (registered.capabilities != nullptr) {
      write = [capabilities = registered.capabilities, options](const system::LocalSystem &local) {
        return capabilities(local, options);
      };
    }
    hooks.push_back({.kind = registered.kind.id,
                     .name = registered.name,
                     .supported = registered.supported,
                     .write = std::move(write),
                     .parse = registered.parse_capabilities});
  }
  return hooks;
}

Registry &Registry::builtin() {
  // Built in place, since the atomic seal makes the table neither copyable nor movable. The initialisation of a
  // function-local static is thread-safe.
  static Registry process_table;
  static const bool SHIPPED = [] {
    register_builtin_backends(process_table);
    return true;
  }();
  (void) SHIPPED;
  return process_table;
}

// The priority order: the first kind every node supports wins.
void register_builtin_backends(Registry &registry) {
  registry.add(rdma::Backend::registry_entry());
  registry.add(afxdp::Backend::registry_entry());
  registry.add(udp::Backend::registry_entry());
}

}  // namespace commpass::backends
