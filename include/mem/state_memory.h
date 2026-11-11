#pragma once

#include <cstddef>

/*
 * The memory behind one application state (layer 1, mem). Anonymous pages at creation, then the pages of the state's
 * BPF map once a kernel-side routine reads it, at the same address throughout. The handle a program holds stays valid.
 * The facade's `create_state` owns one per state (`meta/state.h` is the typed side).
 */

namespace commpass::mem {

/**
 * The memory behind one application state: plain anonymous pages at creation, the pages of the state's BPF map
 * after the offload, always at the same address. The handle `Commpass::create_state` returned stays valid across
 * the offload. Owned jointly by the instance and every handle (a `std::shared_ptr<StateMemory>`); the last owner
 * runs the state's destructor and unmaps.
 *
 * Not copyable, not movable: handles alias the address.
 */
class StateMemory {
 private:
  void *m_address{nullptr};
  std::size_t m_object_size{0};
  std::size_t m_mapped_size{0};
  void (*m_destroy)(void *){nullptr};
  bool m_shared{false};

 public:
  /**
   * `object_size` bytes of zeroed, page-aligned private memory (the size rounded up to the page: a BPF map's mmap takes
   * whole pages).
   * \throws `EnvironmentError` (`allocation`) when the mapping fails ("Failed to map state memory").
   */
  explicit StateMemory(std::size_t object_size);
  StateMemory(const StateMemory &) = delete;
  StateMemory &operator=(const StateMemory &) = delete;
  StateMemory(StateMemory &&) = delete;
  StateMemory &operator=(StateMemory &&) = delete;

  /** Runs the armed destructor on the object, then unmaps. */
  ~StateMemory();

  [[nodiscard]] void *address() const noexcept { return m_address; }

  [[nodiscard]] std::size_t object_size() const noexcept { return m_object_size; }

  [[nodiscard]] std::size_t mapped_size() const noexcept { return m_mapped_size; }

  /** Whether the pages are a BPF map's (after `remap_onto`). */
  [[nodiscard]] bool shared() const noexcept { return m_shared; }

  /** Records the object's destructor, which ~StateMemory runs once an object has been constructed at `address()`. */
  void arm(void (*destroy)(void *)) noexcept { m_destroy = destroy; }

  /**
   * Offloads the object: copies its bytes out, maps the descriptor's pages (`MAP_SHARED | MAP_FIXED`) over this
   * address, copies the bytes back in. On failure the plain pages are untouched and the object intact.
   * \throws `EnvironmentError` (`xdp-setup`) when the kernel refuses the mapping ("Failed to map the state's BPF map
   * over the state memory").
   */
  void remap_onto(int fd);
};

}  // namespace commpass::mem
