#pragma once

#include "xdp/gen/code_builder.h"

#include <any>
#include <bpf/libbpf.h>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

/*
 * A loaded XDP program (layer 6, xdp): the generated C compiled and opened through libbpf, or an object compiled at
 * build time and embedded (the dispatcher, the AF_XDP redirect). The entry function is found by name. The dispatcher
 * attaches one to the interface; a sub-program attaches one into the dispatcher.
 */

namespace commpass::xdp {

/**
 * One BPF object opened through libbpf, with the program in it that is the entry. It is the base of the dispatcher
 * and of the sub-programs. It compiles a builder's C or opens an embedded object; the derived class loads and
 * attaches the program.
 */
class Program {
 private:
  /** Build `builder`'s C, compile it through `Compiler` and open the object (\see open). */
  void compile(const gen::CodeBuilder &&builder, std::string_view entry);

  /** Open `object` from memory and take its program named `entry`: what both constructors end in. */
  void open(std::span<const std::uint8_t> object, std::string_view entry);

 protected:
  /** The opened BPF object, closed with this program. */
  std::unique_ptr<struct bpf_object, decltype(&bpf_object__close)> m_object{nullptr, bpf_object__close};

  /** The entry program, which the object owns; unloaded with this program. */
  std::unique_ptr<struct bpf_program, decltype(&bpf_program__unload)> m_program{nullptr, bpf_program__unload};

  /** The entry program's descriptor; negative until the object is loaded. */
  [[nodiscard]] int program_fd() const noexcept { return bpf_program__fd(m_program.get()); }

 public:
  /** The declaration every generated program gets: the bit a sub-program sets to decide the packet, unsigned as in the
   * embedded programs. */
  static constexpr std::string_view RETURN_NOW_DECLARATION = "#define RETURN_NOW (1u << 31)";

  /**
   * Compile `builder` and take its program named `entry` as this object's program, not the object's first program,
   * which a helper function landing first would be.
   * \throws `ConfigError` (`compiler-missing`) when the node has no clang and its store lacks the object, from
   * `Compiler::compile`.
   * \throws `EnvironmentError` (`xdp-compile`) when clang rejects the program or fails, from `Compiler::compile`.
   * \throws `EnvironmentError` (`xdp-setup`) when the object does not open or holds no program named `entry`.
   */
  Program(gen::CodeBuilder &&builder, std::string_view entry);

  /**
   * An embedded program (the dispatcher, the AF_XDP redirect): the object compiled at build time by clang's BPF
   * target, opened from memory, no compiler at run time.
   * \param object The ELF object's bytes, which outlive this program (a constexpr array of the library).
   * \param entry The program's name in the object.
   * \throws `EnvironmentError` (`xdp-setup`) when the object does not open or holds no program named `entry`.
   */
  Program(std::span<const std::uint8_t> object, std::string_view entry);

  /** The entry's name, as the object knows it. */
  [[nodiscard]] std::string_view name() const noexcept { return bpf_program__name(m_program.get()); }

  Program(Program &&other) noexcept = default;
  virtual ~Program() = default;
};

}  // namespace commpass::xdp
