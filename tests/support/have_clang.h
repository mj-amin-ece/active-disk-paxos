#pragma once

// Whether this host has the compiler of the kernel-side routines. A test that compiles a BPF program skips
// without it.
#include <cstdlib>

namespace test_support {

/** True when `clang` is on `PATH` and runs. */
inline bool have_clang() {
  // NOLINTNEXTLINE(cert-env33-c,bugprone-command-processor): a fixed probe in a test
  return std::system("clang --version > /dev/null 2>&1") == 0;
}

}  // namespace test_support
