#include "xdp/gen/function.h"

#include <fmt/format.h>

/*
 * A function's C text (layer 6, xdp).
 */

namespace commpass::xdp::gen {

[[nodiscard]] std::string Function::to_string() const noexcept {
  std::string code;
  if (section.has_value()) {
    code += fmt::format(R"(SEC("{0}"))", section.value());
    code += '\n';
  }
  if (qualifiers.has_value()) {
    code += fmt::format("{0} ", qualifiers.value());
  }
  code += fmt::format("{0} {1}({2}) {{\n{3}\n}}\n", return_type, name, parameters, body);

  return code;
}

}  // namespace commpass::xdp::gen
