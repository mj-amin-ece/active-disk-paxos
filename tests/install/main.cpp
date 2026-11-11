#include "commpass.h"
#include "system/kernel.h"

#include <iostream>
#include <string>

// A program outside the tree: it includes the installed headers as the examples do in-tree and links one symbol of
// the archive.
int main() {
  commpass::Commpass::Options options{};
  options.backend = commpass::backends::Kind::UDP;
  std::cout << "commpass consumer: backend " << commpass::backends::to_string(*options.backend) << '\n';
  // A symbol of the archive, not of a header: the link is real.
  const commpass::system::KernelVersion required(6, 17);
  return commpass::system::KernelVersion(std::string("6.17.0")) >= required ? 0 : 1;
}
