#include "xdp/gen/code_builder.h"

#include "net/header/frame_header.h"
#include "xdp/gen/snippets.h"

#include <algorithm>

/*
 * The generator's assembly (layer 6, xdp): the parts emitted in order, and the methods that add the pieces every
 * commpass program shares.
 */

namespace commpass::xdp::gen {

CodeBuilder::CodeBuilder(std::string license) : m_license(std::move(license)) {
  for (std::string include : DEFAULT_INCLUDES) {
    add_include(std::forward<std::string>(include));
  }
  // The frame header's size, for the payload offset every sub-program uses. The filter comes with the port
  // (filter_port).
  add_global_declaration(fmt::format("#define COMMPASS_FRAME_HDR {}", net::FrameHeader::size));
}

CodeBuilder &CodeBuilder::filter_port(std::uint16_t port) {
  add_global_declaration(fmt::format("#define COMMPASS_PORT {}", port));
  add_function(snippets::is_commpass_frame());
  return *this;
}

CodeBuilder &CodeBuilder::add_function(Function &&function) {
  m_functions.emplace_back(std::forward<Function>(function));
  return *this;
}

CodeBuilder &CodeBuilder::add_map(Map &&map) {
  m_maps.emplace_back(std::forward<Map>(map));
  return *this;
}

CodeBuilder &CodeBuilder::add_include(std::string &&include) {
  m_includes.emplace("#include " + include);
  return *this;
}

CodeBuilder &CodeBuilder::add_include(std::initializer_list<std::string> &&includes) {
  for (std::string include : includes) {
    add_include(std::move(include));
  }
  return *this;
}

CodeBuilder &CodeBuilder::add_global_declaration(std::string &&declaration) {
  m_global_declarations.emplace_back(std::move(declaration));
  return *this;
}

[[nodiscard]] std::string CodeBuilder::build() const noexcept {
  std::string code;

  for (const auto &include : m_includes) {
    code += include + "\n";
  }
  code += '\n';

  // Declarations first: a map may name a declared value type (the timeout sub-program's struct with its bpf_timer).
  for (const auto &declaration : m_global_declarations) {
    code += declaration + "\n";
  }
  code += '\n';

  for (const auto &map : m_maps) {
    code += map.to_string() + "\n";
  }
  code += '\n';

  for (const auto &function : m_functions) {
    code += function.to_string() + "\n";
  }
  code += '\n';

  code += fmt::format("char _license[] SEC(\"license\") = \"{0}\";\n", m_license);

  return code;
}

CodeBuilder &CodeBuilder::setup_quorum(std::size_t cluster_size, std::size_t rounds, std::size_t min_quorum) {
  // One position count feeds the bitmap and the bounds check, so the two cannot drift apart. It is not `min_quorum`
  // (\see snippets::quorum_map). The rounds size the map and `min_quorum` ends a round.
  add_global_declaration(fmt::format("#define QUORUM_ROUNDS {}", rounds));
  add_global_declaration(snippets::quorum_round_declaration(cluster_size));
  add_map(snippets::quorum_map(cluster_size, rounds));
  add_function(snippets::quorum_add_function(cluster_size, rounds, min_quorum));
  return *this;
}

CodeBuilder &CodeBuilder::setup_state(std::size_t state_size, int state_map_fd) noexcept {
  // A routine that reads no state (size 0, no descriptor) still looks the map up. The kernel refuses a zero-byte
  // value (EINVAL), so the routine gets one byte nobody reads.
  add_map(snippets::state_map(std::max<std::size_t>(state_size, 1), state_map_fd));
  return *this;
}
}  // namespace commpass::xdp::gen
