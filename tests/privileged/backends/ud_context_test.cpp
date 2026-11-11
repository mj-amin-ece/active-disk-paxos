#include "backends/rdma/context/ud_context.h"
#include "commpass.h"
#include "mem/buffered_arena.h"
#include "system/nic/network_interface.h"
#include "two_process.h"
#include "utils/error.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <net/if.h>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

using namespace commpass;
using namespace std::chrono_literals;

namespace {
struct Pattern {
  std::array<std::uint64_t, 64> words;

  static Pattern of(std::uint64_t counter) {
    Pattern pattern{};
    for (std::size_t i = 0; i < pattern.words.size(); ++i) {
      // The counter and the index each multiplied by an odd 64-bit constant, then XORed: every word differs.
      pattern.words[i] = ((counter + 1) * 0x9E3779B97F4A7C15ULL) ^ (i * 0xD1B54A32D192ED03ULL);
    }
    return pattern;
  }
};
}  // namespace

// The UD transport context is dormant: no backend builds it, and it is kept as the datagram alternative. This test
// is what keeps it compiled, constructed and able to carry one datagram over Soft-RoCE. Both sides construct it at
// the same time: its constructor runs an exchange round on the identity port, which the RDMA backend leaves free.
TEST(UdContext, CarriesOneDatagramOverRxe) {
  const char *iface_env = std::getenv("COMMPASS_TEST_IFACE");
  if (iface_env == nullptr || if_nametoindex(iface_env) == 0 || geteuid() != 0) {
    GTEST_SKIP() << "needs root and COMMPASS_TEST_IFACE";
  }
  const std::string iface = iface_env;
  if (!system::NetworkInterface(iface).is_rdma_supported()) {
    GTEST_SKIP() << "the test interface has no RDMA port (rxe0 on the VM)";
  }

  const std::string address = system::NetworkInterface(iface).default_ip().to_string();
  const Commpass::RemoteNodesList peers{{"a", address + ":13485"}, {"b", address + ":13486"}};
  using Type = mem::BufferedArena::BufferType;

  auto body = [&](bool initiator) -> int {
    Commpass instance =
        Commpass::init(iface, peers,
                       Commpass::Options{.backend = backends::Kind::RDMA,
                                         .port = static_cast<std::uint16_t>(initiator ? 13485 : 13486)});
    mem::BufferedArena arena;
    backends::rdma::UDContext context(instance.cluster(), instance.local_system().interface(), arena);
    const system::RemoteSystem &peer = instance.cluster().remotes().front();

    if (initiator) {
      std::this_thread::sleep_for(300ms);  // the responder has posted its receives in its constructor
      const std::size_t slot = arena.first_available<Type::SEND>();
      arena.acquire<Type::SEND>(slot);
      mem::ViewBuffer frame = arena.buffer<Type::SEND>(slot).slice(
          0, backends::rdma::UDContext::Headers::size + sizeof(Pattern));  // the GRH and the frame header
      auto packet = net::Packet<mem::ViewBuffer>::create<backends::rdma::UDContext::Headers>(frame);
      packet.get_body<Pattern>() = Pattern::of(7);

      if (!context.create_send_request(peer.position(), frame)) {
        return 5;  // the device refused the post
      }

      bool sent = false;
      for (int i = 0; i < 5000 && !sent; ++i) {
        context.send_cq().poll([&](const ibv_wc &completion) { sent = completion.status == IBV_WC_SUCCESS; }, false);
        std::this_thread::sleep_for(1ms);
      }
      return sent ? 0 : 2;
    }

    // The responder polls its receive queue until the datagram carries the pattern.
    bool matched = false;
    for (int i = 0; i < 10000 && !matched; ++i) {
      context.receive_cq().poll(
          [&](const ibv_wc &completion) {
            const backends::rdma::WorkRequestID id(completion.wr_id);
            std::optional<backends::rdma::BaseContext::Received> message = context.received(
                completion, arena.buffer<Type::RECEIVE>(id.queue_index()).slice(0, completion.byte_len));
            matched = message.has_value() && message->packet.get_body<Pattern>().words == Pattern::of(7).words;
          },
          false);
      std::this_thread::sleep_for(1ms);
    }
    if (!matched) {
      return 3;
    }

    // A datagram from a queue pair nobody announced is no frame: dropped and counted by the dispatcher, never a
    // throw.
    ibv_wc stranger{};
    stranger.src_qp = 0xFFFFFFU;  // no peer's
    stranger.byte_len = backends::rdma::UDContext::Headers::size + sizeof(Pattern);
    if (context.received(stranger, arena.buffer<Type::RECEIVE>(0).slice(0, stranger.byte_len)).has_value()) {
      return 4;
    }
    return 0;
  };

  test_support::Child responder = test_support::spawn([&] { return body(false); });
  const int initiator_code = body(true);
  EXPECT_EQ(initiator_code, 0);
  EXPECT_EQ(test_support::wait_exit(responder, 30s), 0) << test_support::drain(responder);
}
