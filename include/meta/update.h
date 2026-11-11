#pragma once

#include "meta/expression.h"
#include "utils/error.h"

#include <concepts>
#include <fmt/args.h>
#include <fmt/compile.h>
#include <fmt/format.h>
#include <optional>
#include <type_traits>
#include <typeindex>
#include <vector>

/*
 * The updates of the DSL (layer 5, meta): the statements a kernel-side routine runs on the packet and the state once
 * its condition holds. Each is an expression; they run in registration order. `U` is an update's short name in a
 * program's registrations.
 */

namespace commpass::meta {

/** One statement over the packet and the state: what a kernel-side routine does. */
class Update : public Expression {
 public:
  /** The statement `format_string` renders to over `args` (\see Expression::Expression). */
  template<typename... Args>
  explicit Update(FormatString<Args...> format_string, Args &&...args)
      : Expression(format_string, std::forward<Args>(args)...) {}
};

/**
 * The updates of one kernel-side routine, in registration order. Owns its list: an `std::initializer_list` kept
 * from the construction would die with the full expression it was built in, and a named Updates would read freed
 * memory.
 */
class Updates {
 private:
  std::vector<Update> m_updates;

 public:
  Updates() = delete;

  /** The updates, from any number of `Update`s. */
  template<typename... Args>
    requires(std::same_as<Update, std::remove_cvref_t<Args>> && ...)
  explicit Updates(Args &&...updates) : m_updates{std::forward<Args>(updates)...} {}

  /** The updates, from a brace list (copied: the list's array dies with the full expression). */
  Updates(std::initializer_list<Update> updates) : m_updates(updates) {}

  /** The updates as C statements, one per line, in registration order. */
  [[nodiscard]] std::string to_string() const noexcept {
    std::string result;
    for (const Update &update : m_updates) {
      result += fmt::format("{};\n", update.to_string());
    }
    return result;
  }

  /** Whether any update names a field of the payload (read through `packet`) rather than of a state. */
  [[nodiscard]] bool names_packet() const noexcept {
    for (const Update &update : m_updates) {
      for (const Expression::Field &field : update.fields()) {
        if (!field.state) {
          return true;
        }
      }
    }
    return false;
  }

  /** Checks every update's fields (\see Expression::validate). \throws `ConfigError` (`dsl-field`) when a field names
   * another type than the payload or the state, or lies past their size. */
  void validate(std::uint16_t payload_tag, std::size_t packet_size, std::size_t state_size) const {
    for (const Update &update : m_updates) {
      update.validate(payload_tag, packet_size, state_size);
    }
  }

  /**
   * The one State type the updates name; nullopt when none reads a state.
   * \throws `LogicError` (`bad-argument`) when two updates name different State types ("a kernel-side routine reads
   * one state: its updates name two State types").
   */
  [[nodiscard]] std::optional<std::type_index> state_type() const {
    std::optional<std::type_index> found;
    for (const Update &update : m_updates) {
      const std::optional<std::type_index> type = update.state_type();
      if (!type.has_value()) {
        continue;
      }
      if (found.has_value() && *found != *type) {
        throw LogicError(ErrorCode::BAD_ARGUMENT,
                         "a kernel-side routine reads one state: its updates name two State types");
      }
      found = type;
    }
    return found;
  }
};

}  // namespace commpass::meta

namespace commpass {
using U = meta::Update;
}
