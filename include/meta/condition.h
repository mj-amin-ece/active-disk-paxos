#pragma once

#include "meta/expression.h"

#include <fmt/args.h>
#include <fmt/compile.h>
#include <fmt/format.h>
#include <utility>

/*
 * A condition of the DSL (layer 5, meta): an expression the generated program evaluates as a boolean. It decides
 * whether a kernel-side routine acts on a packet. `C` is its short name in a program's registrations.
 */

namespace commpass::meta {

/** A boolean expression over the packet and the state: when a kernel-side routine acts. */
class Condition : public Expression {
 public:
  /** The condition `format_string` renders to over `args` (\see Expression::Expression). */
  template<typename... Args>
  explicit Condition(FormatString<Args...> format_string, Args &&...args)
      : Expression(format_string, std::forward<Args>(args)...) {}

  /** The condition that always holds: the C constant `1`. */
  static Condition none() noexcept { return Condition("1"); }
};

}  // namespace commpass::meta

namespace commpass {
using C = meta::Condition;
}
