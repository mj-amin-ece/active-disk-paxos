#include "have_clang.h"
#include "xdp/gen/code_builder.h"
#include "xdp/gen/map.h"
#include "xdp/programs/program.h"

#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

using namespace commpass::xdp;
using test_support::have_clang;

namespace {
// Two functions, the helper first in the object: what "the first program of
// the ELF" would have picked.
gen::CodeBuilder two_functions() {
  gen::CodeBuilder builder;
  builder.add_function(gen::Function{.qualifiers = "static __always_inline",
                                     .return_type = "int",
                                     .name = "helper",
                                     .parameters = "int x",
                                     .body = "return x + 1;"});

  builder.add_function(gen::Function{.section = "xdp",
                                     .return_type = "int",
                                     .name = "entry_fn",
                                     .parameters = "struct xdp_md *ctx",
                                     .body = "return helper(0) ? XDP_PASS : XDP_DROP;"});

  return builder;
}
}  // namespace

// The entry is looked up by its name, not taken as "the first program" of the
// ELF. A helper that lands first in the object cannot then be mistaken for the
// entry.
TEST(XdpProgramEntry, TheEntryIsLookedUpByName) {
  if (!have_clang()) {
    GTEST_SKIP() << "clang not installed";
  }

  const Program program(two_functions(), "entry_fn");
  EXPECT_EQ(program.name(), "entry_fn");
}

TEST(XdpProgramEntry, AMissingEntryIsRefusedByName) {
  if (!have_clang()) {
    GTEST_SKIP() << "clang not installed";
  }

  try {
    const Program program(two_functions(), "absent");
    FAIL() << "a name the object does not define must be refused";
  } catch (const std::runtime_error &error) {
    EXPECT_NE(std::string(error.what()).find("absent"), std::string::npos) << error.what();
  }
}

TEST(XdpMap, ThePinPathIsAParameterWithTodaysDefault) {
  const gen::Map map{.name = "state",
                     .key_type = gen::TypeInfo("__u32", 4),
                     .value_type = gen::TypeInfo("__u64", 8),
                     .max_entries = 1};
  EXPECT_EQ(map.pin_path, "/sys/fs/bpf/state");
}

// The bit a sub-program sets to decide the packet is an unsigned constant in the generated programs, as in the
// embedded ones. `1 << 31` overflows an int, which is undefined in C.
TEST(XdpProgram, TheReturnNowBitIsUnsignedInTheGeneratedPrograms) {
  EXPECT_EQ(commpass::xdp::Program::RETURN_NOW_DECLARATION, "#define RETURN_NOW (1u << 31)");
}
