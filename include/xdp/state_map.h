#pragma once

#include <cstddef>

/*
 * The map of an offloaded state (layer 6, xdp): one entry of the state's bytes, mappable into user space. The facade
 * creates it when a kernel-side routine first names the state and shares it with every routine's program by
 * descriptor. `mem::StateMemory` maps its pages over the state's address.
 */

namespace commpass::xdp {

/**
 * The BPF map behind one offloaded state: a one-entry mmapable array whose value is the state's bytes. Created by
 * the facade when the first kernel-side routine that names the state's type is registered; while none is, the state
 * is plain memory and no map exists. The kernel-side programs bind to it through its descriptor (`reuse_fd`), which
 * libbpf duplicates, so the map outlives this handle while a program holds it.
 */
class StateMap {
 private:
  int m_fd{-1};

 public:
  StateMap() = default;
  StateMap(const StateMap &) = delete;
  StateMap &operator=(const StateMap &) = delete;

  /** Takes the other's descriptor; the other forgets it. */
  StateMap(StateMap &&other) noexcept;

  /** Closes this map's descriptor, then takes the other's. */
  StateMap &operator=(StateMap &&other) noexcept;

  /** Closes the descriptor; the kernel keeps the map while a program or a mapping refers to it. */
  ~StateMap();

  /**
   * Create the map: one entry of `value_size` bytes, `BPF_F_MMAPABLE`.
   * \throws `EnvironmentError` (`xdp-setup`) when the kernel refuses ("Failed to create map"): no `CAP_BPF`, a size
   * it cannot map.
   */
  void create(std::size_t value_size);

  /** Close the descriptor and forget it (a failed offload after `create`). */
  void reset() noexcept;

  /** The map's descriptor; -1 when `create` has not run. */
  [[nodiscard]] int fd() const noexcept { return m_fd; }
};

}  // namespace commpass::xdp
