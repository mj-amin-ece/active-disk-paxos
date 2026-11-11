#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

/*
 * The runtime compiler (layer 6, xdp): a kernel-side routine's generated C turned into a BPF ELF object by clang,
 * kept in a store keyed by the source. When clang rejects a program, its diagnostics are in the error. A hit in the
 * store needs no clang; a miss on a node without clang throws `ConfigError` (`compiler-missing`). `Program` compiles
 * through it; the shipped programs (the probe, the dispatcher, the AF_XDP redirect) are compiled at build time
 * instead.
 */

namespace commpass::xdp {

/**
 * The compiler of a kernel-side routine's generated C, with the store of the objects it made.
 *
 * Runs clang as a child process (posix_spawn, no shell), the source in a temporary file and clang's stderr captured
 * into the error it reports when the program is rejected. Objects are kept in a store keyed by the source and the
 * compile flags (\see key_of), so a hit is served without a compiler. The compiler's banner and the multiarch
 * directory are noted beside the object (`<key>.clang`). The source carries this node's port, position and peers,
 * so the store serves the node that made it. On a miss without clang the source is kept under `missing/` and named,
 * for a compile elsewhere. The store is `COMMPASS_XDP_CACHE`, else `$XDG_CACHE_HOME/commpass/xdp`, else
 * `~/.cache/commpass/xdp`, else `commpass-xdp` under the temporary directory.
 */
class Compiler {
 public:
  /**
   * Returns the BPF ELF object of `source`: the store's when it holds one, else the one clang makes, which the store
   * then keeps.
   *
   * \param source the C source of one BPF program.
   * \return the object's bytes.
   * \throws `ConfigError` (`compiler-missing`) when the object is not in the store (or is not an ELF object) and clang
   *        cannot be run. The message names clang, the object, the source kept under the store's `missing/` for a
   *        compile elsewhere, and the routine's user-space twin.
   * \throws `EnvironmentError` (`xdp-compile`) when clang rejects the program or fails otherwise, or the store cannot
   *        be searched or written. For a rejected program the message carries clang's diagnostics and ends with "the
   *        generated program is kept at <path>" (the source, under the store's `rejected/`, to read).
   */
  static std::vector<std::uint8_t> compile(const std::string &source);

  /** \see compile(const std::string &) */
  static std::vector<std::uint8_t> compile(const std::string &&source) { return compile(std::ref(source)); }

  /** The store's directory (see the class comment). */
  static std::filesystem::path cache_dir();

  /** FNV-1a over `text`, 64 bits. */
  static std::uint64_t fingerprint(std::string_view text);

  /** The flags clang compiles a routine with (`-g -O2 -target bpf -c -x c`): part of the store's key, so a change of
   * them never serves an object built with the old ones. */
  static std::string_view compile_flags() noexcept;

  /**
   * The store's key for `source`: the fingerprint of the source and the compile flags, not of the compiler's version.
   * A clang upgrade keeps the node's store: the object is the same program as the verifier sees it. The object's
   * name is `<key>.o`.
   */
  static std::uint64_t key_of(std::string_view source);
};

}  // namespace commpass::xdp
