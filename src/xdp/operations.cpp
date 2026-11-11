#include "xdp/operations.h"

#include "utils/error.h"

#include <cerrno>
#include <cstring>
#include <fmt/format.h>

/*
 * The two libbpf calls (layer 6, xdp). A failure of either is thrown as an `xdp-setup` error.
 */

namespace commpass::xdp {

// The object is not const: the map whose descriptor this replaces is the object's own.
// NOLINTNEXTLINE(misc-const-correctness)
void operations::reuse_map(struct bpf_object *obj, const std::string &map_name, int fd) {
  auto *map = bpf_object__find_map_by_name(obj, map_name.c_str());
  if (map == nullptr) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to find map");
  }

  if (bpf_map__reuse_fd(map, fd) < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to reuse map");
  }
}

int operations::create_map(const gen::Map &map) {
  bpf_map_create_opts opts{};
  opts.sz = sizeof(opts);
  opts.map_flags = map.flags;
  const int fd =
      bpf_map_create(map.map_type, map.name.c_str(), map.key_type.size, map.value_type.size, map.max_entries, &opts);
  if (fd < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP, "Failed to create map");
  }
  if (map.pin && bpf_obj_pin(fd, map.pin_path.c_str()) < 0) {
    throw EnvironmentError(ErrorCode::XDP_SETUP,
                           fmt::format("Failed to pin map {} at {}: {}", map.name, map.pin_path, std::strerror(errno)));
  }
  return fd;
}
}  // namespace commpass::xdp
