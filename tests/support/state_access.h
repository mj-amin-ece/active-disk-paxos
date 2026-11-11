#pragma once

// Test-only access to an instance's states (a friend of Commpass). It tells whether a state of a type is still plain
// memory or has been offloaded into its BPF map, and gives the sizes behind the handle.
#include "commpass.h"

#include <cstddef>
#include <typeindex>

namespace test_support {

struct StateAccess {
  /** The descriptor of the state's BPF map; -1 while the state is plain memory (or no state of the type exists). */
  static int map_fd(const commpass::Commpass &instance, std::type_index type) noexcept {
    return instance.state_map_fd(type);
  }

  /** Whether the first kernel-side routine that reads the type has moved the state into its map. */
  static bool is_offloaded(const commpass::Commpass &instance, std::type_index type) noexcept {
    return map_fd(instance, type) >= 0;
  }

  /** The bytes mapped behind the state (the object's size rounded up to the page); 0 for no state of the type. */
  static std::size_t mapped_size(const commpass::Commpass &instance, std::type_index type) noexcept {
    return instance.state_mapped_size(type);
  }
};

}  // namespace test_support
