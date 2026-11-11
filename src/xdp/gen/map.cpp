#include "xdp/gen/map.h"

#include <fmt/format.h>

/*
 * A map's C declaration (layer 6, xdp): the BTF-defined form libbpf reads from the `.maps` section.
 */

namespace commpass::xdp::gen {

[[nodiscard]] std::string Map::to_string() const noexcept {
  return fmt::format(R"(
struct {{
  __uint(type, {0});
  __uint(map_flags, {1});
  __type(key, {2});
  __type(value, {3});
  __uint(max_entries, {4});
  __uint(pinning, {5});
}} {6} SEC(".maps");
)",
                     static_cast<int>(map_type), flags, key_type.text, value_type.text, max_entries,
                     pin ? "LIBBPF_PIN_BY_NAME" : "LIBBPF_PIN_NONE", name);
}

}  // namespace commpass::xdp::gen
