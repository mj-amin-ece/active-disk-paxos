#pragma once

#include "xdp/gen/code_builder.h"

#include <bpf/bpf.h>

/*
 * The two libbpf calls the loaders wrap (layer 6, xdp). One creates a map in the kernel from its
 * description; the other rewires a map of a freshly opened object to an existing descriptor. The state map and the
 * sub-programs use them; everything else goes through libbpf's object API in `Program`.
 */

namespace commpass::xdp::operations {

/**
 * Create `map` in the kernel (`bpf_map_create`) and pin it when it says so. \return the map's descriptor.
 * \throws `EnvironmentError` (`xdp-setup`) when the kernel refuses the map or the pin.
 */
int create_map(const gen::Map &map);

/**
 * Point the map named `map_name` of the opened, not yet loaded `obj` at the existing map `fd` (`bpf_map__reuse_fd`):
 * how a sub-program shares the state map. \throws `EnvironmentError` (`xdp-setup`) when the object has no such map or
 * libbpf refuses.
 */
void reuse_map(struct bpf_object *obj, const std::string &map_name, int fd);

}  // namespace commpass::xdp::operations
