#pragma once

#include <cstdint>
#include <linux/bpf.h>
#include <string>

/*
 * A map of a generated program (layer 6, xdp): its name, type, key and value types and size, emitted as the
 * BTF-defined map declaration libbpf reads. Also the descriptor it is rewired to at load time when it shares an
 * existing map. The snippets describe the state and quorum maps with it; `operations::create_map` creates one.
 */

namespace commpass::xdp::gen {

/** A C type as the generated program spells it, with its size in bytes (what the kernel is told). */
struct TypeInfo {
  std::string text;
  std::size_t size;

  /** The type `text` of `size` bytes. */
  constexpr TypeInfo(std::string text, std::size_t size) : text(std::move(text)), size(size) {}
};

/**
 * One map of a generated program, described by its name, its type and its key and value types.
 *
 * \par Example
 * \code{.cpp}
 * Map map{
 *   .name = "my_map",
 *   .map_type = BPF_MAP_TYPE_ARRAY,
 *   .key_type = {"int", sizeof(int)},
 *   .value_type = {"__u64", sizeof(std::uint64_t)},
 *   .max_entries = 10
 * };
 * map.to_string();
 * \endcode
 *
 * Output, the type emitted as its number (`BPF_MAP_TYPE_ARRAY` is 2):
 * \code{.c}
 * struct {
 *   __uint(type, 2);
 *   __uint(map_flags, 0);
 *   __type(key, int);
 *   __type(value, __u64);
 *   __uint(max_entries, 10);
 *   __uint(pinning, LIBBPF_PIN_NONE);
 * } my_map SEC(".maps");
 * \endcode
 */
struct Map {
  std::string name;

  /** The map's type, e.g. BPF_MAP_TYPE_ARRAY. */
  bpf_map_type map_type{BPF_MAP_TYPE_ARRAY};

  /** The map's flags, e.g. BPF_F_MMAPABLE. */
  std::uint32_t flags{0};

  /** The key's C type and its size, e.g. `{"int", sizeof(int)}`. */
  TypeInfo key_type;

  /** The value's C type and its size. */
  TypeInfo value_type;
  std::uint32_t max_entries;

  /** Whether the map is pinned: the declaration asks libbpf to pin it by name, and `operations::create_map` pins it at
   * `pin_path`. */
  bool pin{false};

  /** Where `operations::create_map` pins the map when `pin` is set: the one value in use, as the default. */
  std::string pin_path{"/sys/fs/bpf/state"};

  /** An existing map's descriptor this map is rewired to at load time (the shared state map); -1 for a map of its own.
   */
  int reuse_fd{-1};

  /** The map's C text: the BTF-defined declaration libbpf reads from the `.maps` section. */
  [[nodiscard]] std::string to_string() const noexcept;
};

}  // namespace commpass::xdp::gen
