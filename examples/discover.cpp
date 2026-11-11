#include "args.h"
#include "backends/backend.h"
#include "commpass.h"
#include "fatal.h"
#include "utils/error.h"

#include <cstdint>
#include <cstdio>
#include <iostream>
#include <string>

/*
 * discover: the bootstrap on its own. Every peer runs the same command line. The program discovers the cluster,
 * prints what it learnt about each system (interface, addresses, XDP mode, AF_XDP and RDMA support) and the
 * backend the library picked, and exits. With no peers it describes the local system only. It shows `init`'s
 * discovery and the registry's choice. Run: `discover <interface> [name=ip ...]`. It prints one block per system
 * and `Picked backend: K`.
 */

using namespace commpass;

namespace {
/** Prints one system's block: the name, then its interface (local only), addresses and capabilities, one per line. */
void print_info(const std::string &prefix, const std::string &name, const system::System &node) {
  std::cout << prefix << ": " << name << '\n';
  if (node.interface().local()) {
    // A remote's index is meaningful on its host only; the record does not carry it.
    std::cout << "  Interface: " << node.interface().ifindex() << '\n';
  }
  std::cout << "  MAC: " << node.interface().mac().to_string() << '\n';
  std::cout << "  IP: " << node.interface().default_ip().to_string() << '\n';
  std::cout << "  XDP: " << static_cast<std::uint32_t>(node.interface().xdp_support()) << '\n';
  std::cout << "  AF_XDP: " << (node.is_af_xdp_supported() ? "supported" : "not supported") << '\n';
  std::cout << "  RDMA: " << (node.interface().is_rdma_supported() ? "supported" : "not supported") << '\n';
  std::cout << '\n';
}
}  // namespace

/** Parses the command line, discovers the cluster through `init`, and prints the blocks and the picked backend. */
int main(int argc, char **argv) {
  // Line-buffered record lines: the library leaves stdout alone.
  (void) std::setvbuf(stdout, nullptr, _IOLBF, 0);
  try {
    if (argc < 2) {
      throw examples::args::Usage("missing <interface>");
    }
    const auto peers = examples::args::parse_peers(examples::args::words_from(argc, argv, 2), 0);
    Commpass instance = Commpass::init(argv[1], peers);

    // A node started without a peer list has no name: the name is the peer list's word for it.
    const auto &local = instance.local_system();
    print_info("Local system", local.has_name() ? local.name() : "(no peer list, no name)", local);
    std::cout << "  Position: " << instance.cluster().self().value << " of " << instance.cluster().size() << '\n';
    for (const auto &node : instance.cluster().remotes()) {
      print_info("Remote system", node.name(), node);
      std::cout << "  Position: " << node.position().value << '\n';
    }
    std::cout << "Picked backend: " << backends::to_string(instance.backend_kind()) << '\n';
    return 0;
  } catch (const examples::args::Usage &e) {
    std::cerr << e.what() << "\nusage: " << argv[0] << " <interface> [name=ip ...]\n";
    return 1;
  } catch (const std::exception &error) {
    return examples::fatal(error);
  }
}
