#pragma once

#include "meta/condition.h"
#include "meta/update.h"
#include "xdp/operations.h"
#include "xdp/programs/program.h"

#include <cstdint>
#include <span>
#include <string_view>

/*
 * A sub-program (layer 6, xdp): a program attached into one slot of the interface's dispatcher by `freplace`.
 * Generated at run time (the three routines of `subprogs/`) or embedded (the AF_XDP redirect). Also the validation
 * every kernel-side routine's condition and updates go through before any code is generated.
 */

namespace commpass::xdp {

/** A program that replaces one of the dispatcher's slot functions. */
class SubProgram : public Program {
 private:
  std::unique_ptr<struct bpf_link, decltype(&bpf_link__destroy)> m_link{nullptr, &bpf_link__destroy};

 public:
  /**
   * Compile `builder` into a sub-program, and point each map it marks for reuse at its existing descriptor.
   * \param entry the sub-program's entry function in `builder` (`Program`'s).
   */
  SubProgram(gen::CodeBuilder &&builder, std::string_view entry);

  /** An embedded sub-program: `object` opened as it is, no map reused (\see Program's constructor from an object). */
  SubProgram(std::span<const std::uint8_t> object, std::string_view entry);
  SubProgram(SubProgram &&other) noexcept = default;
  ~SubProgram() override = default;

  /**
   * Load the program as an extension (`BPF_PROG_TYPE_EXT`) of the dispatcher's function `function_name` and
   * attach it there (`freplace`): from then on the dispatcher's call of that slot runs this program.
   * \throws `EnvironmentError` (`xdp-setup`) when the target cannot be set, the object cannot be loaded or the attach
   * fails.
   */
  void attach_to_dispatcher(int dispatcher_fd, const std::string &&function_name);

  /**
   * Validate the routine's condition and updates against its payload and state. Every member they name belongs to the
   * payload type `tag` and lies within `packet_size` bytes, or to the state and lies within `state_size` bytes. The
   * three routines' constructors call it before `generate_code`.
   * \return `condition`, for a constructor's initialiser.
   * \throws `ConfigError` (`dsl-field`) when a member is of another type, or past the payload or the state.
   */
  static const meta::Condition &checked(const meta::Condition &condition, const meta::Updates &updates,
                                        std::uint16_t tag, std::size_t packet_size, std::size_t state_size);

  /** A temporary condition would not outlive the reference `checked` returns. */
  static const meta::Condition &checked(meta::Condition &&condition, const meta::Updates &updates, std::uint16_t tag,
                                        std::size_t packet_size, std::size_t state_size) = delete;
};

template<typename T>
concept SubProgramType = std::is_base_of_v<SubProgram, std::decay_t<T>>;

}  // namespace commpass::xdp
