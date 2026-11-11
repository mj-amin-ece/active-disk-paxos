#pragma once

// Test-only access to the XDP dispatcher (a friend): whether the program is still attached, through the link
// descriptor it holds.
#include "xdp/programs/dispatcher.h"

#include <bpf/libbpf.h>
#include <cstdint>
#include <gtest/gtest.h>

namespace test_support {

struct XdpAccess {
  /** The BPF link's descriptor: >= 0 while the program is attached to the interface, -1 otherwise. */
  static int link_fd(const commpass::xdp::Dispatcher &dispatcher) noexcept { return dispatcher.m_link_fd; }

  /** How many of the dispatcher's slots hold a program (the kernel-side routines and the redirect programs). */
  static std::size_t used_slots(const commpass::xdp::Dispatcher &dispatcher) noexcept {
    return dispatcher.m_replaced_programs.count();
  }

  /** The kernel's used word. */
  static std::uint32_t used_word(const commpass::xdp::Dispatcher &dispatcher) { return dispatcher.used_word(); }

  /** Write the kernel's used word directly, past the bitmap: the chain test's lever. */
  static void set_used_word(commpass::xdp::Dispatcher &dispatcher, std::uint32_t word) {
    const std::uint32_t key = 0;
    ASSERT_EQ(bpf_map__update_elem(dispatcher.m_used, &key, sizeof key, &word, sizeof word, BPF_ANY), 0);
  }

  /** The redirect's read-only data map (its port word), for the test of the value set before the load. */
  static struct bpf_map *rodata(const commpass::xdp::SocketRedirect &program) noexcept {
    return bpf_object__find_map_by_name(program.m_object.get(), ".rodata");
  }

  /** The dispatcher's program descriptor, for a test run of the chain. */
  static int program_fd(const commpass::xdp::Dispatcher &dispatcher) noexcept { return dispatcher.program_fd(); }
};

}  // namespace test_support
