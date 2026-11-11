#pragma once

#include "system/nic/xdp_support.h"
#include "utils/constants.h"
#include "utils/error.h"
#include "utils/types.h"
#include "xdp/programs/program.h"
#include "xdp/programs/subprogram.h"
#include "xdp/programs/subprogs/socket_redirect.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <fmt/core.h>
#include <map>
#include <memory>
#include <mutex>
#include <span>

/*
 * The dispatcher (layer 6, xdp): the one XDP program an interface takes, compiled at build time from
 * `src/xdp/dispatcher.c` and embedded. Sixteen no-op slot functions are each replaceable at run time by a sub-program
 * through `freplace`. One `used` word, read once per packet, tells the chain which slots hold a program; the chain
 * calls those alone. One per interface per process, shared by the instances that need it; the facade reaches it
 * through `Commpass::xdp_dispatcher()`.
 */

namespace test_support {
struct XdpAccess;
}  // namespace test_support

namespace commpass::xdp {

/**
 * The dispatcher of one interface: the XDP program through which several programs share the one attach point an
 * interface has.
 *
 * The program holds stub functions, its slots, that other XDP programs replace. Once a slot is replaced, every call
 * of it runs the sub-program. The `used` word says which slots the chain calls: a slot's bit is set after its link is
 * attached and cleared before the link goes. A packet therefore never calls into an empty slot.
 */
class Dispatcher : public Program {
 private:
  friend struct ::test_support::XdpAccess;  // the link descriptor, for the tests

  /** The dispatcher's slots: the slot functions of `src/xdp/dispatcher.c` (`program_0` to `program_15`) and the bits
   * of its `used` word. */
  static constexpr int MAX_PROGRAMS = 16;

  /** Which slots are taken (acquired for a program, whether its link is up yet or not): user space's view of the
   * kernel's `used` word. */
  std::bitset<MAX_PROGRAMS> m_replaced_programs{0};

  /** The object's data section, holding the `used` word; owned by the object (null before the load). */
  struct bpf_map *m_used{nullptr};

  /** The index of the network interface the dispatcher is attached to. */
  int m_ifindex;
  system::XdpSupport m_mode;

  /**
   * The BPF link that holds the program on the interface. The kernel detaches the program when the link's last
   * descriptor closes, so a process that dies leaves nothing on the NIC. -1 when not attached.
   */
  int m_link_fd{-1};

  /** The AF_XDP redirect programs by the instance's port: one per instance, its map keyed by the queue. */
  std::map<std::uint16_t, SocketRedirect> m_afxdp_progs;

  /** The kernel-side routines' sub-programs by slot (null: the slot is free or a redirect program's). */
  std::array<std::unique_ptr<SubProgram>, MAX_PROGRAMS> m_subprograms{};

  /** Each slot's generation: stepped by `remove`, so a handle that names a removed routine is told apart from the
   * slot's next one. */
  std::array<std::uint64_t, MAX_PROGRAMS> m_generations{};

  /**
   * The registrations' lock: a dispatcher shared by two instances takes their kernel-side routines and sockets from
   * two threads at once. The slot bitmap, the sub-programs and the freplace attach are mutated under it. Setup paths
   * only; the hot path never takes it. Recursive: a registration releases a slot through the same lock.
   */
  mutable std::recursive_mutex m_mutex;

 protected:
  /**
   * Set or clear the bit of `slot` in the kernel's `used` word: set after the slot's link is attached, cleared before
   * it is destroyed.
   * \throws `EnvironmentError` (`xdp-setup`) when the word cannot be read or written.
   */
  void set_used_bit(std::size_t slot, bool used);

  /**
   * Takes a free slot and marks it taken in the bitset.
   * \param front whether to take the lowest free slot, the first the chain calls, or the highest, the last.
   * \return the slot's index.
   * \throws `ConfigError` (`capacity`) when every slot is taken.
   */
  std::size_t acquire_program_slot(bool front = true);

  /**
   * Marks `slot` free in the bitset.
   * \throws `LogicError` (`slot-state`) when the slot is outside the table or is not taken.
   */
  void release_program_slot(std::size_t slot);

 public:
  /**
   * The dispatcher of `ifindex`: the embedded object loaded and attached in mode `xdp_support` through a BPF link.
   * \throws `EnvironmentError` (`xdp-setup`) when `xdp_support` is `XdpSupport::NONE`, when the object cannot be
   * loaded, or when it has no data section for the `used` word.
   * \throws `EnvironmentError` (`xdp-attach`) when the link cannot be created.
   */
  Dispatcher(int ifindex, system::XdpSupport xdp_support);

  /** The dispatcher's object: `src/xdp/dispatcher.c` compiled at build time by clang's BPF target with BTF. */
  [[nodiscard]] static std::span<const std::uint8_t> embedded_object() noexcept;

  /** The `used` word as the kernel holds it: bit `i` set when the chain calls slot `i`.
   * \throws `EnvironmentError` (`xdp-setup`) when the word cannot be read. */
  [[nodiscard]] std::uint32_t used_word() const;

  /**
   * The one dispatcher of `ifindex` in this process. The interface takes one XDP program, so two instances that both
   * need the hook share it through a process-wide table keyed by ifindex, reference counted. The last owner detaches
   * it, and a later caller attaches a fresh one. The AF_XDP backend binds one socket per queue of its set. Two
   * processes on one host, or two instances in one process, are refused by the registry after discovery unless their
   * queue sets are steered and disjoint.
   * \throws `EnvironmentError` (`xdp-setup`) when the table has no live dispatcher for the interface and the object
   * cannot be loaded, from the constructor.
   * \throws `EnvironmentError` (`xdp-attach`) when the link cannot be created, from the constructor.
   */
  [[nodiscard]] static std::shared_ptr<Dispatcher> shared(int ifindex, system::XdpSupport xdp_support);

  /** Takes the other's program, link and sub-programs; the other no longer owns the link (the lock is each object's
   * own). */
  Dispatcher(Dispatcher &&other) noexcept;

  /** Closes the link, and the kernel detaches the program from the interface with it. */
  ~Dispatcher() override;

  /** The sub-program in `slot`. \throws `LogicError` (`slot-state`) when the slot holds no kernel-side routine. */
  [[nodiscard]] SubProgram &program_in_slot(std::size_t slot);

  /** Build the AF_XDP redirect program for the frames addressed to `port` and attach it in the highest free slot,
   * the last to run. An instance re-created on the port finds its program in place. */
  void emplace_afxdp_program(std::uint16_t port) {
    const std::scoped_lock lock(m_mutex);
    if (m_afxdp_progs.contains(port)) {
      return;
    }
    const std::size_t program_slot = acquire_program_slot(false);
    try {
      m_afxdp_progs.try_emplace(port, port);
      m_afxdp_progs.at(port).attach_to_dispatcher(bpf_program__fd(m_program.get()),
                                                  "program_" + std::to_string(program_slot));
      set_used_bit(program_slot, true);  // after the link: the chain calls a slot that holds a program
    } catch (...) {
      m_afxdp_progs.erase(port);  // a failed attach leaves the slot free and no half-built program behind
      release_program_slot(program_slot);
      throw;
    }
  }

  /**
   * Construct a sub-program, claim a dispatcher slot for it, and attach it.
   *
   * The sub-program is built before the slot is claimed, and that order is load-bearing. A sub-program constructor
   * can throw, and a slot claimed first would stay marked used for the dispatcher's lifetime, since nothing releases
   * it on the way out. Sixteen such failures and every later registration reports `"No more program slots
   * available"` instead of the real cause. Building first means a throwing constructor leaves the dispatcher exactly
   * as it found it.
   *
   * \param args the sub-program's constructor arguments.
   * \return the slot the sub-program holds (its handle's; `program_at` reaches the program).
   */
  template<typename T, typename... Args>
  std::size_t emplace_program(Args &&...args) {
    auto subprogram = std::make_unique<T>(std::forward<Args>(args)...);
    const std::scoped_lock lock(m_mutex);
    const std::size_t program_slot = acquire_program_slot(true);
    try {
      subprogram->attach_to_dispatcher(bpf_program__fd(m_program.get()), "program_" + std::to_string(program_slot));
      set_used_bit(program_slot, true);  // after the link: the chain calls a slot that holds a program
    } catch (...) {
      release_program_slot(program_slot);  // a failed attach leaves the slot free (the generation stays)
      throw;
    }
    m_subprograms[program_slot] = std::move(subprogram);
    return program_slot;
  }

  /**
   * The sub-program in `slot`, as its type.
   * \throws `LogicError` (`slot-state`) when the slot holds no kernel-side routine. Throws `std::bad_cast` when it
   * holds another kind.
   */
  template<typename T>
  [[nodiscard]] T &program_at(std::size_t slot) {
    const std::scoped_lock lock(m_mutex);
    SubProgram &program = program_in_slot(slot);
    return dynamic_cast<T &>(program);
  }

  /**
   * Detach the routine in `slot` and free the slot for the next registration: its link goes with the program, and
   * the dispatcher's stub runs again. The slot's generation steps, so the handles that named the routine are stale.
   * \throws `LogicError` (`slot-state`) when the slot holds no kernel-side routine.
   */
  void remove(std::size_t slot);

  /** The slot's generation: what a handle compares its own to.
   * \throws `LogicError` (`slot-state`) when `slot` is past the slots. */
  [[nodiscard]] std::uint64_t generation_of(std::size_t slot) const;

  /** Whether `slot` holds a sub-program whose generation is `generation` now: a handle's validity, never a throw. A
   * slot past the dispatcher's is not held. */
  [[nodiscard]] bool holds(std::size_t slot, std::uint64_t generation) const noexcept;

  /** The AF_XDP redirect program of the instance on `port`. Throws `std::out_of_range` when none was emplaced. */
  SocketRedirect &get_afxdp_program(std::uint16_t port);
};

}  // namespace commpass::xdp
