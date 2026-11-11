#include "backends/registry.h"
#include "commpass.h"
#include "io_uring/register.h"

#include <iostream>
#include <string>

// A backend outside the tree, built from the installed headers alone and registered by the program. The sources of
// the io_uring example backend are compiled against the installed package, entered into the process table and
// found by name.
int main() {
  commpass::backends::Registry &table = commpass::backends::Registry::builtin();
  examples::uring::register_io_uring(table);
  const auto kind = table.find("IO_URING");
  if (!kind.has_value() || *kind != examples::uring::Backend::KIND) {
    std::cerr << "plugin: IO_URING is not in the table under its name\n";
    return 1;
  }
  std::cout << "commpass plugin: " << commpass::backends::to_string(*kind) << " registered after "
            << table.entries().size() - 1 << " shipped backends; io_uring "
            << (examples::uring::Backend::kernel_has_io_uring() ? "available" : "refused") << " on this kernel\n";
  return commpass::backends::to_string(*kind) == "IO_URING" ? 0 : 1;
}
