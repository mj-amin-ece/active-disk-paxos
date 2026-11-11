#pragma once

// A two-process RDMA rig for the privileged tests. This process is `a`; a child serves as `b` on the test interface
// until a Quit frame reaches it. The child is killed instead when a test left a pair in the error state and no frame
// can cross it.
#include "backends/backend.h"
#include "backends/one_sided.h"
#include "commpass.h"
#include "meta/payload_tag.h"
#include "net/frame.h"
#include "system/nic/network_interface.h"
#include "two_process.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace test_support {

struct RdmaQuit {
  std::uint64_t magic;
};

constexpr std::uint64_t RDMA_QUIT = 0x5155495421212123ULL;

/** A sink that notices the Quit frame and nothing else. */
struct RdmaNoOpSink : public commpass::backends::FrameSink {
  bool quit{false};

  void operator()(commpass::net::Frame<> &frame) override {
    quit = quit || (frame.tag() == commpass::meta::tag_of<RdmaQuit>() && frame.get<RdmaQuit>().magic == RDMA_QUIT);
  }
};

inline const char *rdma_test_iface() {
  return std::getenv("COMMPASS_TEST_IFACE");
}

/** The peer: serves the plane (its NIC answers the one-sided operations) until a Quit frame or 30 s. */
inline int rdma_server(const std::string &interface, const commpass::Commpass::RemoteNodesList &peers,
                       std::uint16_t port) {
  using namespace std::chrono_literals;
  commpass::Commpass server = commpass::Commpass::init(
      interface, peers, commpass::Commpass::Options{.backend = commpass::backends::Kind::RDMA, .port = port});

  RdmaNoOpSink sink;
  const auto give_up = std::chrono::steady_clock::now() + 30s;
  while (!sink.quit && std::chrono::steady_clock::now() < give_up) {
    (void) server.backend().poll(8, sink);
  }
  return sink.quit ? 0 : 4;
}

/** The rig: this process's instance `a`, the child that serves as `b`, and the completions the handler of `a` saw. */
struct RdmaRig {
  commpass::Commpass a;
  Child child;
  commpass::net::Position b_position;
  commpass::backends::OneSided *plane;
  std::vector<commpass::backends::OneSided::Completion> seen;

  /** The peer's body: the interface, the peer list and the peer's port; rdma_server by default. */
  using Peer = int (*)(const std::string &, const commpass::Commpass::RemoteNodesList &, std::uint16_t);

  /**
   * \param overlay the system configuration of the `a` instance (its power level is the RDMA wait) and its
   * balanced_grace; the backend and the port are the rig's.
   * \param peer the child's body; rdma_server serves the plane until a Quit.
   */
  static std::optional<RdmaRig> make(std::uint16_t a_port, std::uint16_t b_port,
                                     const commpass::Commpass::Options &overlay = {}, Peer peer = rdma_server) {
    if (geteuid() != 0 || rdma_test_iface() == nullptr) {
      return std::nullopt;
    }
    const std::string interface = rdma_test_iface();
    if (!commpass::system::NetworkInterface(interface).is_rdma_supported()) {
      return std::nullopt;
    }

    const std::string address = commpass::system::NetworkInterface(interface).default_ip().to_string();
    const commpass::Commpass::RemoteNodesList peers{{"a", address + ":" + std::to_string(a_port)},
                                                    {"b", address + ":" + std::to_string(b_port)}};

    auto child = spawn([&] { return peer(interface, peers, b_port); });
    commpass::Commpass instance =
        commpass::Commpass::init(interface, peers,
                                 commpass::Commpass::Options{.backend = commpass::backends::Kind::RDMA,
                                                             .system = overlay.system,
                                                             .port = a_port,
                                                             .balanced_grace = overlay.balanced_grace});

    commpass::backends::OneSided *plane = instance.backend().one_sided();
    RdmaRig rig{.a = std::move(instance),
                .child = std::move(child),
                .b_position = commpass::net::Position{},
                .plane = plane,
                .seen = {}};
    rig.b_position = rig.a.cluster().position("b");
    return rig;
  }

  void install_handler() {
    plane->set_completion_handler(
        [this](const commpass::backends::OneSided::Completion &completion) { seen.push_back(completion); });
  }

  bool poll_until(const std::function<bool()> &done, std::chrono::milliseconds budget) {
    RdmaNoOpSink sink;
    const auto give_up = std::chrono::steady_clock::now() + budget;
    while (!done() && std::chrono::steady_clock::now() < give_up) {
      (void) a.backend().poll(8, sink);
    }
    return done();
  }

  /** Tell the peer to exit and wait for it: its exit code (0 on a Quit). */
  int finish() {
    using namespace std::chrono_literals;
    RdmaQuit quit{RDMA_QUIT};
    for (int i = 0; i < 5; ++i) {
      (void) a.backend().send(b_position, quit);
      std::this_thread::sleep_for(100ms);
    }
    return wait_exit(child, 30s);
  }

  /** A test whose last verb put a pair in the error state: no Quit can cross it, the peer is killed and reaped. */
  void finish_after_error() {
    using namespace std::chrono_literals;
    ::kill(child.pid, SIGKILL);
    (void) wait_exit(child, 5s);
  }
};

}  // namespace test_support
