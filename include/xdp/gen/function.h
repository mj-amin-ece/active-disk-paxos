#pragma once

#include <optional>
#include <string>

/*
 * A function of a generated program (layer 6, xdp): its section, qualifiers, signature and body as text, emitted
 * as C by `to_string`. The snippets and the sub-programs describe their functions with it.
 */

namespace commpass::xdp::gen {

/**
 * One function of a generated program, described as text.
 *
 * \par Example
 * \code{.cpp}
 * Function function{
 *   .section = "xdp",
 *   .return_type = "int",
 *   .name = "pass",
 *   .parameters = "struct xdp_md *ctx",
 *   .body = "return XDP_PASS;"
 * };
 * function.to_string();
 * \endcode
 * Output:
 * \code{.c}
 * SEC("xdp")
 * int pass(struct xdp_md *ctx) {
 * return XDP_PASS;
 * }
 * \endcode
 */
struct Function {
  /** The ELF section, emitted as a `SEC("...")` line above the function. A function with one is a program. */
  std::optional<std::string> section{std::nullopt};

  /** What goes before the return type, e.g. "static inline". */
  std::optional<std::string> qualifiers{std::nullopt};

  /** The return type, e.g. "void". */
  std::string return_type;

  /** The function's name, unique in the program. */
  std::string name;

  /** The parameters without the parentheses, e.g. "int a, int b". */
  std::string parameters;

  /** The statements between the braces, pasted as they are. */
  std::string body;

  /** The function's C text: the section line when there is one, the qualifiers, the signature, the body in braces. */
  [[nodiscard]] std::string to_string() const noexcept;
};

}  // namespace commpass::xdp::gen
