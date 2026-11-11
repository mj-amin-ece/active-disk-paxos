#pragma once

// A shell command run from a test. The privileged tests set up the host with `ip` (a veth pair, an address, a
// network namespace) and `nft` (a netfilter rule), and take it down the same way.
#include <cstdlib>
#include <string>

namespace test_support {

/** Runs `command` through `std::system` and returns its status: 0 when the command exited with 0. */
inline int shell(const std::string &command) {
  // NOLINTNEXTLINE(cert-env33-c,bugprone-command-processor): ip(8) or nft(8) in a test
  return std::system(command.c_str());
}

}  // namespace test_support
