#include "xdp/programs/subprogram.h"

#include "utils/error.h"

/*
 * A sub-program's attach and validation (layer 6, xdp).
 */

namespace commpass {
void xdp::SubProgram::attach_to_dispatcher(int dispatcher_fd, const std::string &&function_name) {
  bpf_program__set_type(m_program.get(), BPF_PROG_TYPE_EXT);
  if (bpf_program__set_attach_target(m_program.get(), dispatcher_fd, function_name.c_str()) < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to attach program to dispatcher");
  }

  if (bpf_object__load(m_object.get()) < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to load BPF subprogram object");
  }

  m_link.reset(bpf_program__attach_freplace(m_program.get(), dispatcher_fd, function_name.c_str()));
  if (!m_link) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to attach program to dispatcher");
  }
}

xdp::SubProgram::SubProgram(std::span<const std::uint8_t> object, std::string_view entry) : Program(object, entry) {}

xdp::SubProgram::SubProgram(xdp::gen::CodeBuilder &&builder, std::string_view entry)
    : Program(std::forward<gen::CodeBuilder>(builder), entry) {
  for (const auto &map : builder.maps()) {
    if (map.reuse_fd != -1) {
      operations::reuse_map(m_object.get(), map.name, map.reuse_fd);
    }
  }
}

const meta::Condition &xdp::SubProgram::checked(const meta::Condition &condition, const meta::Updates &updates,
                                                std::uint16_t tag, std::size_t packet_size, std::size_t state_size) {
  condition.validate(tag, packet_size, state_size);
  updates.validate(tag, packet_size, state_size);
  return condition;
}
}  // namespace commpass
