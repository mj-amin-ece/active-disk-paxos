// A fixture of the bit-operation check: operations written inside the argument of a macro, as an expectation of
// a test is. The check finds them whether or not the macro is defined where the file is parsed.
#pragma once

#define REQUIRE_THAT(expression) ((void) (expression))

inline void in_a_defined_macro(unsigned flags, unsigned count) {
  REQUIRE_THAT((flags & 0x10U) != 0);
  REQUIRE_THAT(count * 14U);
}

inline void in_an_undefined_macro(unsigned flags) {
  EXPECT_SOMETHING((flags | 0x20U) != 0);
}

#include <sys/wait.h>

// The mask under `WIFEXITED` is written in the C library's header, not here: nothing to explain in this file.
inline void through_a_macro_of_another_header(int status) {
  REQUIRE_THAT(WIFEXITED(status));
}
