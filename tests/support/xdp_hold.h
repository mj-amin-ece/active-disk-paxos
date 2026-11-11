#pragma once

// Test-only: hold the probe's program on an interface in generic mode for a while, through a BPF link, as the
// dispatcher's own attach is. A legacy attach would be replaced by the probe's legacy attach; a link refuses both
// the probe and another link. `attached` says when the program is on; the holder detaches at the end by closing
// the link.
#include "xdp/attach_mode.h"

#include <atomic>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <gtest/gtest.h>
#include <linux/if_link.h>
#include <thread>
#include <unistd.h>

namespace test_support {

/** Loads the probe's program, holds it on `ifindex` through a link for `hold`, then closes the link. `attached` is set
 * once the program is on. */
inline void hold_probe(int ifindex, std::chrono::milliseconds hold, std::atomic<bool> &attached) {
  const auto elf = commpass::xdp::probe_program();
  struct bpf_object *object = bpf_object__open_mem(elf.data(), elf.size(), nullptr);
  ASSERT_NE(object, nullptr);
  struct bpf_program *program = bpf_object__find_program_by_name(object, "xdp_main");
  ASSERT_NE(program, nullptr);
  ASSERT_EQ(bpf_object__load(object), 0) << strerror(errno);

  bpf_link_create_opts options{};
  options.sz = sizeof(options);
  options.flags = XDP_FLAGS_SKB_MODE;
  const int link = bpf_link_create(bpf_program__fd(program), ifindex, BPF_XDP, &options);
  ASSERT_GE(link, 0) << strerror(-link);

  attached.store(true);
  std::this_thread::sleep_for(hold);
  close(link);  // the kernel detaches the program with the link
  bpf_object__close(object);
}

/** Wait for the holder's program to be on, bounded: a holder whose attach failed must not hang the test. */
inline bool wait_attached(const std::atomic<bool> &attached,
                          std::chrono::milliseconds bound = std::chrono::milliseconds(2000)) {
  const auto deadline = std::chrono::steady_clock::now() + bound;
  while (!attached.load()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

}  // namespace test_support
