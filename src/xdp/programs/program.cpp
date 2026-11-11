#include "xdp/programs/program.h"

#include "utils/error.h"
#include "xdp/compiler.h"

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <string>

/*
 * The compile-and-open of a program (layer 6, xdp): the builder's C through the runtime compiler, or an embedded
 * object as it is. The ELF is opened by libbpf, the entry found by name.
 */

namespace commpass::xdp {

void Program::compile(const gen::CodeBuilder &&builder, std::string_view entry) {
  const std::string code = builder.build();
  const std::vector<std::uint8_t> bytecode = Compiler::compile(code);
  open(bytecode, entry);
}

void Program::open(std::span<const std::uint8_t> object, std::string_view entry) {
  m_object.reset(bpf_object__open_mem(object.data(), object.size(), nullptr));
  if (!m_object) {
    throw EnvironmentError(ErrorCode::XDP_SETUP,
                           fmt::format("the BPF object of '{}' does not open: {}", entry, strerror(errno)));
  }

  // By name, not "the first program of the object": a helper that lands first is not the entry. A borrowed pointer,
  // like next_program's.
  m_program.reset(bpf_object__find_program_by_name(m_object.get(), std::string(entry).c_str()));
  if (!m_program) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, fmt::format("BPF program '{}' not found in the object", entry));
  }
}

Program::Program(std::span<const std::uint8_t> object, std::string_view entry) {
  open(object, entry);
}

Program::Program(gen::CodeBuilder &&builder, std::string_view entry) {
  // RETURN_NOW is bit 31 of a slot function's return value, above XDP's verdicts (0 to 4). A sub-program that wants
  // its verdict applied at once sets it; the dispatcher strips it and returns the verdict (\see Dispatcher).
  builder.add_global_declaration(std::string(RETURN_NOW_DECLARATION));
  compile(std::forward<gen::CodeBuilder>(builder), entry);
}

}  // namespace commpass::xdp
