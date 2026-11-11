#pragma once

#include "utils/error.h"

#include <exception>
#include <iostream>

/*
 * How an example ends on an error (the programs' layer, above the facade). The library fails fast: an error of
 * `init`, or of a call after it, is a wrong argument or a host that cannot do what was asked. The protocol cores do
 * the same with `std::runtime_error` for a cluster they cannot serve. The `main` of every top-level program under
 * `examples/` catches `std::exception` around its body and returns `examples::fatal(error)`, so no such error ends a
 * program in an abort. The short programs under `examples/clean/` do not: they keep the paper's shape.
 */

namespace examples {

/**
 * Prints one line on the standard error: `fatal: <code>: <message>` for an error of the library, `fatal: <message>`
 * for any other exception. The code is the stable part, for a script to match. The message is for the person reading.
 * \return 1, the program's exit code
 */
inline int fatal(const std::exception &error) {
  std::cerr << "fatal: ";
  if (const auto *coded = dynamic_cast<const commpass::Error *>(&error); coded != nullptr) {
    std::cerr << commpass::to_string(coded->code()) << ": ";
  }
  std::cerr << error.what() << '\n';
  return 1;
}

}  // namespace examples
