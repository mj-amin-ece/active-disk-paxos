#pragma once

// A variadic shim over libbpf's print callback type: the callback takes a va_list, which a test cannot build by
// hand.
#include <bpf/libbpf.h>
#include <cstdarg>

namespace test_support {

// The callback takes a va_list, which only a variadic function can build.
// NOLINTNEXTLINE(cert-dcl50-cpp,modernize-avoid-variadic-functions)
inline int call_libbpf_print(libbpf_print_fn_t callback, enum libbpf_print_level level, const char *format, ...) {
  va_list arguments;
  va_start(arguments, format);
  const int rc = callback(level, format, arguments);
  va_end(arguments);
  return rc;
}

}  // namespace test_support
