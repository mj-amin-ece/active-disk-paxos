#pragma once

#include "xdp/gen/function.h"
#include "xdp/gen/map.h"

#include <bpf/libbpf.h>
#include <fmt/format.h>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

/*
 * The generator of a BPF program's C (layer 6, xdp): includes, global declarations, maps and functions collected
 * and emitted in that order. The pieces every commpass program shares (the frame filter, the state map, the quorum's
 * map and vote) each have a method. The generated sub-programs build their source through it.
 */

namespace commpass::xdp::gen {

/**
 * Builds the C source of one BPF program from its parts: the includes, the global declarations, the maps and the
 * functions. `build()` emits them in that order, then the license line. The builder adds no entry function: the
 * caller adds a function with a section name, and `Program` finds it by its name.
 */
class CodeBuilder {
 private:
  /** The includes every generated program starts with: the BPF helpers, the Ethernet, IP and UDP headers. */
  static constexpr auto DEFAULT_INCLUDES = {"<bpf/bpf_helpers.h>", "<linux/bpf.h>",     "<string.h>",
                                            "<linux/if_ether.h>",  "<linux/ip.h>",      "<linux/in.h>",
                                            "<linux/udp.h>",       "<bpf/bpf_endian.h>"};

  std::vector<Function> m_functions;
  std::vector<Map> m_maps;

  /** Emitted after the includes and before the maps, so a map may name a type declared here. */
  std::vector<std::string> m_global_declarations;

  /** The `#include` lines, each once, kept in descending alphabetical order. */
  std::set<std::string, std::greater<>> m_includes;

  std::string m_license;

 public:
  /**
   * A builder that holds the default includes and the frame header's size (`COMMPASS_FRAME_HDR`).
   *
   * \param license the program's license. The kernel offers some helpers to GPL programs only.
   */
  explicit CodeBuilder(std::string license = "GPL");

  /** Adds a function; the functions are emitted in the order they were added. \return this builder. \see Function */
  CodeBuilder &add_function(Function &&function);

  /** Adds a map; the maps are emitted in the order they were added. \return this builder. \see Map */
  CodeBuilder &add_map(Map &&map);

  /** The maps added so far: what a sub-program rewires to existing descriptors (`reuse_fd`). */
  [[nodiscard]] const std::vector<Map> &maps() const noexcept { return m_maps; }

  /**
   * Adds text of file scope, such as a `#define` or a struct declaration. The declarations are emitted in the order
   * they were added. \return this builder.
   */
  CodeBuilder &add_global_declaration(std::string &&declaration);

  /**
   * Adds an include. The includes open the program in descending alphabetical order, each once.
   *
   * \param include the header with its brackets or quotes and without the directive: `<linux/bpf.h>`, `"my_header.h"`.
   * \return this builder.
   */
  CodeBuilder &add_include(std::string &&include);

  /** Add several includes (\see add_include). */
  CodeBuilder &add_include(std::initializer_list<std::string> &&includes);

  /**
   * Returns the program's C source: the includes, the global declarations, the maps and the functions, each group
   * followed by a blank line, then the license line (`char _license[] SEC("license") = "GPL";`).
   */
  [[nodiscard]] std::string build() const noexcept;

  /**
   * Adds the rounds map and the vote function of a kernel-side quorum: `QUORUM_ROUNDS`, the round struct's
   * declaration, `quorum_map(cluster_size, rounds)` and `quorum_add_function(cluster_size, rounds, min_quorum)`.
   *
   * The bitmap is sized from `cluster_size`, not from `min_quorum`: a sender's bit is the position its frame header
   * names. `min_quorum` only decides when a round is done, and the caller compares it against the tally `quorum_add`
   * returns.
   *
   * \param cluster_size the positions of the cluster, self included (`cluster.size()`).
   * \param rounds the entries of the table (the registration's `rounds`; 1 for the one-round form).
   * \param min_quorum the distinct senders at which a round is done.
   * \return this builder.
   */
  CodeBuilder &setup_quorum(std::size_t cluster_size, std::size_t rounds, std::size_t min_quorum);

  /**
   * Adds the frame filter, `is_commpass_frame`, for the UDP port of the process the program acts for
   * (`COMMPASS_PORT`). Every generated sub-program adds it: its receive function calls the filter first.
   * \param port the process's identity port (`Options::port`)
   * \return this builder.
   */
  CodeBuilder &filter_port(std::uint16_t port);

  /**
   * Adds the state map: one mmapable entry of the state's bytes (`snippets::state_map`).
   *
   * \param state_size the size of the state in bytes; 0 for a routine that reads no state, which gets a one-byte map
   * nobody reads (the kernel refuses a zero-byte value).
   * \param state_map_fd the descriptor of the map of an offloaded state, which this map is rewired to; -1 for a map
   * of the program's own.
   * \return this builder.
   */
  CodeBuilder &setup_state(std::size_t state_size, int state_map_fd) noexcept;
};

}  // namespace commpass::xdp::gen
