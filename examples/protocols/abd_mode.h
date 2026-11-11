#pragma once

#include "abd_core.h"
#include "args.h"

#include <optional>
#include <string_view>

/*
 * The <mode> word of the two CAS-ABD programs, `abd.cpp` and `abd_ycsb.cpp` (the programs' layer): the plane their
 * registers run on. `register_load.cpp` has a parser of its own: it takes no `auto` and gives the library's plane.
 */

namespace abd {

/**
 * Parses the <mode> word into a plane: `message` or `onesided`. `auto` gives nothing, and the program then creates
 * each register through `AtomicRegister::with_auto`. Throws `examples::args::Usage` on another word.
 */
inline std::optional<Plane> parse_mode(std::string_view word) {
  if (word == "message") {
    return Plane::MESSAGE;
  }
  if (word == "onesided") {
    return Plane::ONE_SIDED;
  }
  if (word == "auto") {
    return std::nullopt;
  }
  throw examples::args::Usage("mode must be auto|message|onesided");
}

}  // namespace abd
