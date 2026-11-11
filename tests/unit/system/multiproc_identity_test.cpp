// Several commpass processes per host: identity is the (default IP, UDP port) tuple, not the bare IP. These tests
// pin the four places where that matters: the peer-list parse, the init-time self-filter, the cluster's tuple
// resolution, and AF_XDP's rule for such a cluster.
#include "commpass.h"
#include "discovery/bootstrap.h"
#include "mem/buffer.h"
#include "net/address/ip_address.h"
#include "net/frame.h"
#include "net/header/frame_header.h"
#include "net/oob_header.h"
#include "net/socket.h"
#include "peers.h"
#include "privilege.h"
#include "probe_backend.h"
#include "system/cluster.h"
#include "system/index.h"
#include "system/peer_list.h"
#include "system/record.h"
#include "system/system.h"
#include "utils/constants.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace commpass;

namespace {

/**
 * Lowers the global log level for a scope, then puts back the level that was in force before it, read from
 * `Logger::level()`. The logger is a process-wide singleton: `Commpass::init` applies `Options::log_level` over it,
 * and an earlier test may have moved it. Restoring `DEFAULT_LEVEL` instead would change the level for everything
 * that runs after this scope.
 */
class LogLevelGuard {
 public:
  explicit LogLevelGuard(LogLevel level) : m_previous(Logger::get().level()) { Logger::get().set_level(level); }

  LogLevelGuard(const LogLevelGuard &) = delete;
  LogLevelGuard(LogLevelGuard &&) = delete;

  ~LogLevelGuard() { Logger::get().set_level(m_previous); }

 private:
  LogLevel m_previous;
};

constexpr std::uint16_t PORT_P1 = 13300;
constexpr std::uint16_t PORT_P2 = 13301;
// A port no peer speaks from: what the twin's first (rejected) record claims.
constexpr std::uint16_t LIAR_PORT = 13999;
// The local process's own port in the `discovery::exchange` round below.
constexpr std::uint16_t PORT_LOCAL = 13302;
// The retransmit tests get ports of their own because they stage a dropped datagram. If the retransmit regresses,
// their bootstrap thread hangs on the watchdog and keeps its port for the rest of the process. Sharing ports would
// turn that one failure into a "Failed to bind socket" in every later test.
constexpr std::uint16_t RETRY_PORT_P1 = 13310;
constexpr std::uint16_t RETRY_PORT_P2 = 13311;
constexpr std::uint16_t RETRY_PORT_LOCAL = 13312;
// The late-hello round below: a "peer" still in discovery, and us in exchange.
constexpr std::uint16_t LATE_PORT_PEER = 13313;
constexpr std::uint16_t LATE_PORT_LOCAL = 13314;
// The busy-socket round: two twins, a stranger flooding us, and our own port.
constexpr std::uint16_t BUSY_PORT_P1 = 13315;
constexpr std::uint16_t BUSY_PORT_P2 = 13316;
constexpr std::uint16_t BUSY_PORT_LOCAL = 13317;
constexpr std::uint16_t BUSY_PORT_NOISE = 13318;
// The bootstrap-deadline rounds. Ports of their own for the same reason the retransmit ones have theirs. These
// rigs stage a peer that never answers, so a regression leaves a thread sitting on the port for the rest of the
// process.
constexpr std::uint16_t DEADLINE_PORT_SILENT = 13319;
constexpr std::uint16_t DEADLINE_PORT_LOCAL = 13320;
constexpr std::uint16_t FOREVER_PORT_SILENT = 13321;
constexpr std::uint16_t FOREVER_PORT_LOCAL = 13322;
constexpr std::uint16_t DEADLINE_PORT_EXCHANGE_SILENT = 13323;
constexpr std::uint16_t DEADLINE_PORT_EXCHANGE_LOCAL = 13324;
// The IP liar: two fake peers on one port, one per loopback address.
constexpr std::uint16_t IP_LIAR_PORT_PEERS = 13341;
constexpr std::uint16_t IP_LIAR_PORT_LOCAL = 13342;
// Short enough to keep the suite quick, long enough to clear a couple of retransmit ticks of 150 ms each. The
// deadline is only checked on a wakeup.
constexpr std::chrono::milliseconds SHORT_DEADLINE{300};

}  // namespace

// ---------------------------------------------------------------------------
// (a) peer-list parse: `name=ip[:port]`
// ---------------------------------------------------------------------------

TEST(MultiProcIdentity, PeerAddressCarriesAnOptionalPort) {
  const auto with_port = system::parse_endpoint("10.0.0.1:13300");
  EXPECT_EQ(with_port.ip.to_string(), "10.0.0.1");
  EXPECT_EQ(with_port.port, 13300);

  // No colon: the port is the default, as in a list written for one process per host.
  const auto without_port = system::parse_endpoint("10.0.0.1");
  EXPECT_EQ(without_port.ip.to_string(), "10.0.0.1");
  EXPECT_EQ(without_port.port, constants::DEFAULT_PORT);
}

TEST(MultiProcIdentity, MalformedPeerAddressThrows) {
  // Every one of these is a misconfiguration that must not silently become DEFAULT_PORT. They are a non-numeric
  // port, an empty one, trailing junk, port 0 (it names no process), one past the 16-bit range and a space before
  // the port.
  for (const std::string entry :
       {"10.0.0.1:x", "10.0.0.1:", "10.0.0.1:13300x", "10.0.0.1:0", "10.0.0.1:65536", "10.0.0.1: 13300"}) {
    try {
      (void) system::parse_endpoint(entry);
      ADD_FAILURE() << "accepted a malformed peer address: " << entry;
    } catch (const commpass::ConfigError &e) {
      EXPECT_EQ(e.code(), commpass::ErrorCode::INVALID_ADDRESS) << entry;
    }
  }

  // A bad IP still surfaces IpAddress' own error.
  EXPECT_THROW((void) system::parse_endpoint("not-an-ip:13300"), commpass::ConfigError);
}

// ---------------------------------------------------------------------------
// (b) self-filter: the bound port is what tells a process which entry is itself
// ---------------------------------------------------------------------------

TEST(MultiProcIdentity, SelfFilterMatchesTheTupleNotTheIp) {
  const std::string host = "10.0.0.1";
  const Commpass::RemoteNodesList entries{
      {"p1", host + ":" + std::to_string(PORT_P1)},
      {"p2", host + ":" + std::to_string(PORT_P2)},
      {"other", "10.0.0.2"},
  };

  const auto peers = system::resolve_peer_list(entries, {net::IpAddress(host), PORT_P2});
  ASSERT_EQ(peers.size(), 3U);

  // The co-hosted twin is a remote, at its own port. Resolving self by IP alone would claim its entry, and
  // discovery would then wait forever for the process that is this one.
  EXPECT_EQ(peers[0].name, "p1");
  EXPECT_FALSE(peers[0].is_self);
  EXPECT_EQ(peers[0].endpoint.port, PORT_P1);

  EXPECT_TRUE(peers[1].is_self) << "the entry naming this process's own port is self";

  EXPECT_FALSE(peers[2].is_self);
  EXPECT_EQ(peers[2].endpoint.port, constants::DEFAULT_PORT);

  // Exactly one entry is self.
  std::size_t selves = 0;
  for (const auto &peer : peers) {
    selves += peer.is_self ? 1 : 0;
  }
  EXPECT_EQ(selves, 1U);
}

// A list with a repeated entry throws `ConfigError` (`invalid-address`). Accepted, it would hang discovery in
// silence. The (ip, port) tuple is the identity every downstream table keys on. The twin would collapse into its
// sibling there while the discovery loop still waits for the count the list declared. Rootless: pure list parsing,
// no NIC.
TEST(MultiProcIdentity, DuplicateEndpointIsRefused) {
  try {
    (void) system::resolve_peer_list({{"p1", "10.0.0.1:13300"}, {"p2", "10.0.0.2:13300"}, {"p3", "10.0.0.1:13300"}},
                                     {net::IpAddress("10.0.0.2"), 13300});
    FAIL() << "a peer list repeating an (ip, port) must be refused";
  } catch (const commpass::ConfigError &e) {
    // A duplicate entry is an invalid list. The message names the endpoint.
    EXPECT_EQ(e.code(), commpass::ErrorCode::INVALID_ADDRESS);
  }

  // The names differing changes nothing: only the tuple is an identity.
  EXPECT_THROW((void) system::resolve_peer_list({{"alice", "10.0.0.1"}, {"bob", "10.0.0.1"}},
                                                {net::IpAddress("10.0.0.9"), constants::DEFAULT_PORT}),
               std::runtime_error);

  // An implicit DEFAULT_PORT collides with the same port written out, since the check runs on the parsed endpoint
  // and not on the entry's string.
  EXPECT_THROW((void) system::resolve_peer_list(
                   {{"p1", "10.0.0.1"}, {"p2", "10.0.0.1:" + std::to_string(constants::DEFAULT_PORT)}},
                   {net::IpAddress("10.0.0.9"), constants::DEFAULT_PORT}),
               std::runtime_error);

  // The controls. Two processes on one host at different ports are what the tuple identity is for and stay legal
  // here. Only AF_XDP may refuse them, later and for its own reason. An empty list stays legal too.
  EXPECT_NO_THROW((void) system::resolve_peer_list({{"p1", "10.0.0.1:13300"}, {"p2", "10.0.0.1:13301"}},
                                                   {net::IpAddress("10.0.0.1"), 13300}));
  EXPECT_NO_THROW((void) system::resolve_peer_list({{"p1", "10.0.0.1"}, {"p2", "10.0.0.2"}},
                                                   {net::IpAddress("10.0.0.1"), constants::DEFAULT_PORT}));
  EXPECT_NO_THROW((void) system::resolve_peer_list({}, {net::IpAddress("10.0.0.1"), 13300}));
}

TEST(MultiProcIdentity, ColocatedPeersAreDetectedByIp) {
  EXPECT_TRUE(system::has_colocated_peers({{"p1", "10.0.0.1:13300"}, {"p2", "10.0.0.1:13301"}}));
  EXPECT_FALSE(system::has_colocated_peers({{"p1", "10.0.0.1"}, {"p2", "10.0.0.2"}}));
  EXPECT_FALSE(system::has_colocated_peers({}));
}

TEST(MultiProcIdentity, PeerListWithoutASelfEntryIsRefused) {
  // Nothing in the list is this process, so its hellos would leave from a source port no peer has listed. Every
  // peer would drop them as foreign, and every node would wait forever. A warning is not enough for a hang nobody
  // sees. The list throws `ConfigError` (`peer-list-without-self`), and the message carries the tuple to compare
  // against.
  try {
    (void) system::resolve_peer_list({{"p1", "10.0.0.1:13300"}, {"p2", "10.0.0.1:13301"}},
                                     {net::IpAddress("10.0.0.1"), 13302});
    FAIL() << "a list without this process must be refused";
  } catch (const ConfigError &e) {
    EXPECT_EQ(e.code(), ErrorCode::PEER_LIST_WITHOUT_SELF);
    EXPECT_NE(std::string(e.what()).find("10.0.0.1:13302"), std::string::npos) << e.what();
  }

  // A list that names this process resolves.
  EXPECT_EQ(system::resolve_peer_list({{"p1", "10.0.0.1:13300"}, {"p2", "10.0.0.1:13301"}},
                                      {net::IpAddress("10.0.0.1"), 13301})
                .size(),
            2U);

  // An empty list is single-node mode, not a misconfiguration.
  EXPECT_TRUE(system::resolve_peer_list({}, {net::IpAddress("10.0.0.1"), 13301}).empty());
}

// ---------------------------------------------------------------------------
// (c) tuple resolution
// ---------------------------------------------------------------------------

// The one key derivation behind the discovery map, the cluster Index and the `discovery::exchange` dedup. If they
// ever disagreed on what "the same peer process" means, a co-hosted twin would be collapsed into its sibling in
// whichever of them got it wrong.
TEST(MultiProcIdentity, EndpointKeyDistinguishesColocatedProcesses) {
  const net::IpAddress host("10.3.3.1");
  EXPECT_NE(system::endpoint_key(host, PORT_P1), system::endpoint_key(host, PORT_P2))
      << "same IP, different ports must not collapse";
  EXPECT_NE(system::endpoint_key(host, PORT_P1), system::endpoint_key(net::IpAddress("10.3.3.2"), PORT_P1));
  EXPECT_EQ(system::endpoint_key(host, PORT_P1), system::endpoint_key(host, PORT_P1));
  EXPECT_EQ(system::endpoint_key(host, PORT_P1), system::endpoint_key(system::Endpoint{host, PORT_P1}));

  // The packing is (host-order ip << 16 | port), pinned so the two halves can never overlap for the ports and
  // subnets a deployment uses.
  EXPECT_EQ(system::endpoint_key(host, PORT_P1), (static_cast<std::uint64_t>(host.get_host_u32()) << 16U) | PORT_P1);
}

// Rootless half: the index itself. Two processes on one host differ only in their port, so an IP-keyed lookup
// collapses them onto whichever was added last. Every reply would land in one process's action chain.
TEST(MultiProcIdentity, IndexResolvesColocatedProcessesByTuple) {
  const net::IpAddress host("10.3.3.1");
  auto first = register_test::make_remote(host, "p1", system::Role::MEMBER, PORT_P1);
  auto second = register_test::make_remote(host, "p2", system::Role::MEMBER, PORT_P2);
  ASSERT_EQ(first.port(), PORT_P1);
  ASSERT_EQ(second.port(), PORT_P2);

  system::Index index;
  index.add(first.set_position(net::Position{0}));
  index.add(second.set_position(net::Position{1}));

  EXPECT_EQ(index.by_endpoint(host, PORT_P1), net::Position{0});
  EXPECT_EQ(index.by_endpoint(host, PORT_P2), net::Position{1});
  EXPECT_FALSE(index.by_endpoint(host, 13999).has_value());
  EXPECT_FALSE(index.by_endpoint(net::IpAddress("10.3.3.2"), PORT_P1).has_value());
}

// Cluster-level half: a Cluster owns a LocalSystem, built here over the loopback.
TEST(MultiProcIdentity, ClusterResolvesColocatedProcessesByTuple) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const net::IpAddress host("10.3.4.1");
  system::Cluster cluster(std::string("lo"));
  test_support::assign_positions(cluster,
                                 {{.name = "p1", .ip = host.to_string(), .port = PORT_P1},
                                  {.name = "p2", .ip = host.to_string(), .port = PORT_P2}});
  cluster.add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, PORT_P1));
  cluster.add_remote(register_test::make_remote(host, "p2", system::Role::MEMBER, PORT_P2));
  ASSERT_EQ(cluster.remotes().size(), 2U);

  ASSERT_TRUE(cluster.discovered_position(host, PORT_P1).has_value());
  ASSERT_TRUE(cluster.discovered_position(host, PORT_P2).has_value());
  EXPECT_EQ(&cluster.remote(*cluster.discovered_position(host, PORT_P1)), cluster.remotes().data());
  EXPECT_EQ(&cluster.remote(*cluster.discovered_position(host, PORT_P2)), &cluster.remotes()[1]);

  // An unknown tuple is a miss in the non-throwing lookup the receive paths use. A position nobody has throws
  // `LogicError` (`unknown-position`).
  EXPECT_FALSE(cluster.discovered_position(host, 13999).has_value());
  EXPECT_THROW((void) cluster.remote(net::Position{9}), commpass::LogicError);
}

// ---------------------------------------------------------------------------
// (d) AF_XDP in a multi-process cluster: decided from the records, not the list
// ---------------------------------------------------------------------------

// AF_XDP's rule is one process per queue set, decided from the records after discovery (steering and disjoint
// sets, `afxdp_addressable`; the registry tests pin it). A colocated peer list is therefore not refused before the
// Commpass object exists. With an explicit AF_XDP the init goes on to the XDP probe the explicit request makes,
// which throws `EnvironmentError` (`xdp-attach`) without root. As root it goes on to discovery, where nobody
// answers and the deadline throws `EnvironmentError` (`peer-unreachable`). It never fails with
// `one-process-per-host`, which is a rule for a plug-in (no shipped kind sets the entry flag).
TEST(MultiProcIdentity, AfXdpColocationIsDecidedFromTheRecords) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const Commpass::RemoteNodesList colocated{
      {"p1", "127.0.0.1:13390"},
      {"p2", "127.0.0.1:13391"},
  };

  try {
    (void) Commpass::init(
        "lo", colocated,
        {.backend = backends::Kind::AFXDP, .port = 13390, .bootstrap_timeout = std::chrono::milliseconds(200)});
    FAIL() << "nobody answered: the init cannot complete";
  } catch (const commpass::Error &e) {
    EXPECT_NE(e.code(), commpass::ErrorCode::ONE_PROCESS_PER_HOST) << "the records decide, not the peer list";
    EXPECT_TRUE(e.code() == commpass::ErrorCode::XDP_ATTACH || e.code() == commpass::ErrorCode::PEER_UNREACHABLE)
        << e.what();
  }
}

// Port 0 is not an identity: bind(2) would assign an ephemeral port while the record still advertises 0. Peers
// would clamp that back to DEFAULT_PORT, and the guard comparing the record with the source port would then drop
// every datagram this process sends. Discovery would hang on every node, in silence. Rootless: `init` throws
// `ConfigError` (`invalid-option`) before anything that needs root.
TEST(MultiProcIdentity, ZeroPortIsRefused) {
  try {
    (void) Commpass::init("lo", {{"p1", "10.0.0.1"}}, {.port = 0});
    FAIL() << "Options::port = 0 must be refused";
  } catch (const commpass::ConfigError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::INVALID_OPTION);
  }
}

// ---------------------------------------------------------------------------
// Options::port reaches the local system (non-default value, so deleting the
// plumb fails the test instead of coinciding with the default).
// ---------------------------------------------------------------------------

TEST(MultiProcIdentity, OptionsPortReachesTheLocalSystem) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass instance = Commpass::init("lo", {}, {.port = 4242});
  EXPECT_EQ(instance.local_system().port(), 4242)
      << "Options::port must be recorded on the local system before the record is serialized";
}

// Options::bootstrap_timeout has to reach the cluster, and no other test sees whether it does.
// `discovery::exchange` is called by the RDMA contexts, which are handed a Cluster and never see the Options.
// Every other test of the deadline goes through discovery, which takes the option itself. Without this test,
// deleting the one line of the Commpass constructor that sets it would leave them all green. An RDMA bring-up
// would then wait forever, in silence.
//
// An empty peer list is the cheapest rig: the line runs before the single-node early return, so no socket and no
// discovery round are needed. The skip is the same as in the test above.
TEST(MultiProcIdentity, OptionsBootstrapTimeoutReachesTheCluster) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  Commpass instance = Commpass::init("lo", {}, {.bootstrap_timeout = SHORT_DEADLINE});
  EXPECT_EQ(instance.cluster().bootstrap_timeout(), SHORT_DEADLINE)
      << "Options::bootstrap_timeout must reach the cluster, or exchange_data waits forever";

  // The control: the default really is wait-forever, so the assertion above cannot pass by coincidence.
  Commpass unbounded = Commpass::init("lo", {});
  EXPECT_FALSE(unbounded.cluster().bootstrap_timeout().has_value());
}

// ---------------------------------------------------------------------------
// End-to-end: a real discovery round against a second "process" on this host.
// ---------------------------------------------------------------------------

namespace {

using Datagram = std::vector<std::uint8_t>;

/**
 * An OOB datagram: the 8-byte header (phase, flag) followed by `payload`.
 *
 * `version` is a parameter so a test can forge an older binary's datagram. It defaults to this build's, which is
 * what every live-peer helper below wants.
 */
Datagram oob_datagram(net::OobPhase phase, std::uint8_t flag, std::span<const std::uint8_t> payload,
                      std::uint16_t version = net::OOB_VERSION) {
  const net::OobHeader header{
      .magic = net::OOB_MAGIC,
      .version = version,
      .phase = static_cast<std::uint8_t>(phase),
      .flag = flag,
  };

  Datagram out(net::OOB_HEADER_SIZE + payload.size());
  std::memcpy(out.data(), &header, net::OOB_HEADER_SIZE);
  std::ranges::copy(payload, out.begin() + net::OOB_HEADER_SIZE);
  return out;
}

// An older wire version, with the record size it had. The two are named so the intent survives the next change of
// the version. Those of version 3 stand in for any older binary: its record was 44 bytes, where the
// `DiscoveryRecord` of this build is 85.
constexpr std::uint16_t OOB_VERSION_OLDER = 3;
constexpr std::size_t OLDER_RECORD_SIZE = 44;

/**
 * A discovery datagram advertising `advertised_port`, built from a real LocalSystem through the record, numbering
 * the sender `position`. That is the position the receiver's list gives that endpoint, or the cross-check refuses
 * it. `flag` defaults to 1 (a reply, which the receiver must not answer). Pass 0 for an initial hello, the datagram
 * a peer still stuck in discovery keeps re-sending.
 */
Datagram discovery_reply(std::uint16_t advertised_port, std::uint8_t flag = 1,
                         net::Position position = net::Position{0}) {
  system::LocalSystem local(std::string("lo"));
  local.set_port(advertised_port);
  std::array<std::uint8_t, system::DiscoveryRecord::SIZE> record{};
  system::DiscoveryRecord::of(local, position, {}).write(record);
  return oob_datagram(net::OobPhase::DISCOVERY, flag, record);
}

/**
 * Another commpass process on this host: binds `port` and, for every datagram it receives, sends back `replies` in
 * order. It binds every address of the host, or `address` alone when one is given.
 *
 * It is passive on purpose. The code under test only hears from it if it addressed (127.0.0.1, port) first.
 * A self-filter matching on the IP alone would not do that, having claimed this entry as itself. The socket is
 * bound in the constructor, on the caller's thread, so there is no start-order race.
 */
class FakeColocatedPeer {
 public:
  /**
   * \param drop_first how many received datagrams to swallow before answering any. This is how a lost initial is
   *        staged. The sender gets no reply and must ask again on its own, which is what the bootstrap retransmit
   *        is for. 0 (the default) answers everything.
   */
  FakeColocatedPeer(std::uint16_t port, std::vector<Datagram> replies, std::size_t drop_first = 0,
                    const std::string &address = "0.0.0.0")
      : m_stop(std::make_shared<std::atomic<bool>>(false)), m_received(std::make_shared<std::atomic<std::size_t>>(0)) {
    m_socket.bind(port, net::IpAddress(address));  // a specific loopback address lets two fakes share one port

    m_thread = std::thread([replies = std::move(replies), fd = m_socket.fd(), stop = m_stop, received = m_received,
                            drop_first] {
      std::size_t dropped = 0;
      while (!stop->load()) {
        struct pollfd poll_entry{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&poll_entry, 1, 50) <= 0) {
          continue;
        }

        std::array<std::uint8_t, 256> scratch{};
        struct sockaddr_in from{};
        socklen_t from_length = sizeof(from);
        if (::recvfrom(fd, scratch.data(), scratch.size(), 0, reinterpret_cast<struct sockaddr *>(&from), &from_length)
            <= 0) {
          continue;
        }

        received->fetch_add(1);
        if (dropped < drop_first) {
          ++dropped;
          continue;
        }

        for (const auto &reply : replies) {
          (void) ::sendto(fd, reply.data(), reply.size(), 0, reinterpret_cast<struct sockaddr *>(&from), sizeof(from));
        }
      }
    });
  }

  /** How many datagrams this "process" has received, dropped ones included. */
  [[nodiscard]] std::size_t received() const { return m_received->load(); }

  /** Stop answering. The socket stays open for send_to. */
  void stop() {
    m_stop->store(true);
    if (m_thread.joinable()) {
      m_thread.join();
    }
  }

  /** Send raw bytes from this "process"'s port to `target_port` on loopback. */
  void send_to(std::uint16_t target_port, std::span<const std::uint8_t> data) const {
    struct sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(target_port);
    target.sin_addr.s_addr = net::IpAddress("127.0.0.1").get_network_u32();

    ASSERT_NE(::sendto(m_socket.fd(), data.data(), data.size(), 0, reinterpret_cast<struct sockaddr *>(&target),
                       sizeof(target)),
              -1);
  }

  FakeColocatedPeer(const FakeColocatedPeer &) = delete;
  FakeColocatedPeer(FakeColocatedPeer &&) = delete;

  ~FakeColocatedPeer() { stop(); }

 private:
  net::Socket m_socket{AF_INET, SOCK_DGRAM, 0};
  std::shared_ptr<std::atomic<bool>> m_stop;
  std::shared_ptr<std::atomic<std::size_t>> m_received;
  std::thread m_thread;
};

/**
 * Runs `body` on a detached thread and returns whether it finished within 20 s.
 *
 * The regressions these tests guard block in recvfrom instead of returning a wrong answer, and a hung suite says
 * far less than a failure. Everything the body touches is captured by value or through a shared_ptr, so a timeout
 * cannot dangle.
 */
template<typename Body>
[[nodiscard]] bool run_with_watchdog(Body &&body) {
  const auto done = std::make_shared<std::promise<void>>();
  const auto future = done->get_future();
  std::thread([body = std::forward<Body>(body), done] mutable {
    body();
    done->set_value();
  }).detach();
  return future.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
}

}  // namespace

// ---------------------------------------------------------------------------
// (e) the wire-version gate: an older binary's datagram must never be parsed
// ---------------------------------------------------------------------------

// An older binary's record has another layout: version 3's was 44 bytes, where the `DiscoveryRecord` of this
// build is 85. The version in the header tells the two apart before any field is read, so a datagram of another
// version is dropped whole and never parsed. The record's own version byte is the second guard, pinned by
// tests/unit/discovery/record_test.cpp. The header check is tested directly: the full discovery loop needs a live
// socket, which adds nothing to what is pinned here.
//
// The test fails if OOB_VERSION is ever 3 again, since `oob_header_accept` below would then take the older
// header.
TEST(MultiProcIdentity, AnOlderDiscoveryDatagramIsRefused) {
  ASSERT_NE(net::OOB_VERSION, OOB_VERSION_OLDER)
      << "OOB_VERSION is back at 3: an older peer's record would be truncated into ours and misparsed";

  // A faithful older discovery datagram: this build's magic and phase, the older version and its payload size.
  const std::vector<std::uint8_t> older_record(OLDER_RECORD_SIZE, 0xAB);
  const Datagram older_datagram = oob_datagram(net::OobPhase::DISCOVERY, 0, older_record, OOB_VERSION_OLDER);
  ASSERT_EQ(older_datagram.size(), net::OOB_HEADER_SIZE + OLDER_RECORD_SIZE);

  net::OobHeader header{};
  std::memcpy(&header, older_datagram.data(), net::OOB_HEADER_SIZE);
  EXPECT_EQ(header.magic, net::OOB_MAGIC) << "the forgery must differ from ours ONLY in the version";
  EXPECT_EQ(header.version, OOB_VERSION_OLDER);

  // Both header checks refuse it: the bootstrap loops use the phase-specific form, the data plane the
  // phase-agnostic one. An older straggler must not be accepted by either, nor handed to the action chain as a
  // payload.
  EXPECT_FALSE(net::oob_header_accept(header, net::OobPhase::DISCOVERY))
      << "an older discovery datagram must be refused by the version check";
  EXPECT_FALSE(net::oob_header_is_ours(header)) << "an older straggler is not one of ours on the data plane either";

  // The same forgery in the EXCHANGE phase: the version is checked independently of the phase, so the refusal
  // holds there too.
  const Datagram older_exchange = oob_datagram(net::OobPhase::EXCHANGE, 0, older_record, OOB_VERSION_OLDER);
  net::OobHeader exchange_header{};
  std::memcpy(&exchange_header, older_exchange.data(), net::OOB_HEADER_SIZE);
  EXPECT_FALSE(net::oob_header_accept(exchange_header, net::OobPhase::EXCHANGE));
  EXPECT_FALSE(net::oob_header_is_ours(exchange_header));

  // The control: the same datagram at this build's version, with a payload of the current size, is accepted.
  // Without it the test would still pass if the check refused everything.
  const std::vector<std::uint8_t> record(system::DiscoveryRecord::SIZE, 0xAB);
  const Datagram current = oob_datagram(net::OobPhase::DISCOVERY, 0, record);
  net::OobHeader current_header{};
  std::memcpy(&current_header, current.data(), net::OOB_HEADER_SIZE);
  EXPECT_TRUE(net::oob_header_accept(current_header, net::OobPhase::DISCOVERY));
  EXPECT_TRUE(net::oob_header_is_ours(current_header));

  // The two differ in size on the wire too. An older binary would cut the longer datagram to its own buffer and
  // pass its exact-length check, which is why the version is checked first (net/oob_header.h).
  EXPECT_NE(older_datagram.size(), current.size());
}

// The whole feature in one round: a peer list naming this host twice. The instance must recognise the entry
// carrying its own bound port as itself, keep the twin as a remote, and record the twin's port.
TEST(MultiProcIdentity, DiscoveryKeepsTheColocatedTwinAsARemote) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // Every reply sends two records. The first lies about its port: it claims LIAR_PORT while speaking from PORT_P1.
  // The honest one follows. The instance must drop the liar and take the honest record.
  const Datagram liar = [] {
    const auto record = test_support::record_of({.name = "liar", .ip = "127.0.0.1", .port = LIAR_PORT});
    return oob_datagram(net::OobPhase::DISCOVERY, 1, record);
  }();
  const Datagram honest = discovery_reply(PORT_P1);
  const auto twin = std::make_shared<FakeColocatedPeer>(PORT_P1, std::vector<Datagram>{liar, honest});

  struct Result {
    std::size_t remotes{0};
    std::uint16_t remote_port{0};
    std::string remote_name;
    std::string local_name;
    std::uint16_t local_port{0};
    std::size_t deliveries{0};
    std::uint16_t data_sender_port{0};
    std::string error;
  };

  auto result = std::make_shared<Result>();
  const auto done = std::make_shared<std::promise<void>>();
  const auto future = done->get_future();

  const Commpass::RemoteNodesList peers{
      {"p1", "127.0.0.1:" + std::to_string(PORT_P1)},
      {"p2", "127.0.0.1:" + std::to_string(PORT_P2)},
  };

  // Detached with a watchdog: a regression here blocks in recvfrom instead of returning a wrong answer, and a hung
  // suite says far less than a failure.
  std::thread([peers, result, done, twin, honest] {
    try {
      Commpass instance = Commpass::init("lo", peers, {.backend = backends::Kind::UDP, .port = PORT_P2});
      result->remotes = instance.cluster().remotes().size();
      if (result->remotes == 1) {
        result->remote_port = instance.cluster().remotes().front().port();
        result->remote_name = instance.cluster().remotes().front().name();
      }
      result->local_name = instance.local_system().name();
      result->local_port = instance.local_system().port();

      // The data plane, on the same port discovery just released. The twin stops answering first, so nothing else
      // is in flight.
      twin->stop();

      // The frames here are hand-built with tag 0, which is no routine's: the data socket is polled with a sink of
      // the test's own.
      struct Deliveries : public backends::FrameSink {
        Commpass &instance;
        std::shared_ptr<Result> result;
        Deliveries(Commpass &owner, std::shared_ptr<Result> shared) : instance(owner), result(std::move(shared)) {}
        void operator()(net::Frame<> &received) override {
          ++result->deliveries;
          result->data_sender_port = instance.cluster().remote(received.sender()).port();
        }
      } sink(instance, result);

      // Poll for `budget`, or until a frame arrives when one is expected.
      const auto pump = [&](std::chrono::milliseconds budget, bool expect_one) {
        const std::size_t before = result->deliveries;
        const auto until = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < until && (!expect_one || result->deliveries <= before)) {
          if (instance.backend().poll(8, sink) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }
      };

      // A frame from the twin: the header names the twin's position (0: the lower port of the pair) and the eight
      // payload bytes.
      std::array<std::uint8_t, net::FrameHeader::size + 8> payload{};
      net::FrameHeader frame;
      frame.set_tag(0).set_sender(net::Position{0}).set_length(8);
      std::memcpy(payload.data(), &frame, net::FrameHeader::size);
      for (std::size_t i = 0; i < 8; ++i) {
        payload[net::FrameHeader::size + i] = static_cast<std::uint8_t>(i + 1);
      }
      twin->send_to(PORT_P2, payload);
      pump(std::chrono::milliseconds(2000), true);

      // From the same known endpoint, bytes that are not a frame of this cluster. None reaches the action chain:
      // - noise,
      // - a header whose length runs past the bytes,
      // - a header naming a position the cluster does not have,
      // - a header naming another peer's position.
      std::array<std::uint8_t, 64> noise{};
      noise[0] = 0x42;
      twin->send_to(PORT_P2, noise);
      pump(std::chrono::milliseconds(500), false);

      frame.set_length(9999);
      std::memcpy(payload.data(), &frame, net::FrameHeader::size);
      twin->send_to(PORT_P2, payload);
      pump(std::chrono::milliseconds(500), false);

      frame.set_sender(net::Position{7}).set_length(8);
      std::memcpy(payload.data(), &frame, net::FrameHeader::size);
      twin->send_to(PORT_P2, payload);
      pump(std::chrono::milliseconds(500), false);

      frame.set_sender(net::Position{1});  // our own position, from the twin's endpoint
      std::memcpy(payload.data(), &frame, net::FrameHeader::size);
      twin->send_to(PORT_P2, payload);
      pump(std::chrono::milliseconds(500), false);

      // A late bootstrap datagram from that same known (ip, port) must be dropped, not handed to the action chain
      // as a payload. That holds in either phase, since both run on the identity port.
      twin->send_to(PORT_P2, honest);  // DISCOVERY straggler
      pump(std::chrono::milliseconds(2000), false);

      const std::array<std::uint8_t, 4> qpn{9, 9, 9, 9};
      const Datagram exchange_straggler = oob_datagram(net::OobPhase::EXCHANGE, 1, qpn);
      twin->send_to(PORT_P2, exchange_straggler);
      pump(std::chrono::milliseconds(2000), false);
    } catch (const std::exception &e) {
      result->error = e.what();
    }
    done->set_value();
  }).detach();

  ASSERT_EQ(future.wait_for(std::chrono::seconds(20)), std::future_status::ready)
      << "discovery never completed: the self-filter most likely claimed the twin's entry";
  ASSERT_TRUE(result->error.empty()) << "init threw: " << result->error;

  EXPECT_EQ(result->remotes, 1U) << "the co-hosted twin must stay a remote";
  EXPECT_EQ(result->remote_port, PORT_P1)
      << "the twin's first record advertised " << LIAR_PORT << " while speaking from " << PORT_P1
      << "; it must have been dropped for the honest one";
  EXPECT_EQ(result->remote_name, "p1");
  EXPECT_EQ(result->local_name, "p2") << "the entry with our own port names us";
  EXPECT_EQ(result->local_port, PORT_P2);

  // The UDP backend bound this process's port, or the payload would never have arrived, and resolved its sender by
  // the tuple.
  EXPECT_EQ(result->deliveries, 1U)
      << "expected exactly the one user frame: 0 means the data plane is not on Options::port "
         "(or the tuple did not resolve), >1 means a late bootstrap datagram (discovery or "
         "exchange phase), noise, or a frame with a bad length or sender reached the action chain";
  EXPECT_EQ(result->data_sender_port, PORT_P1) << "the sender must resolve to the twin process";
}

// ---------------------------------------------------------------------------
// (f) bootstrap retransmission: neither phase may depend on a single datagram
// ---------------------------------------------------------------------------

// No test here checks that a retransmit tick swallows a failed send. The round (src/discovery/round.cpp) counts
// the failure, logs one debug line and lets the next tick repair, while the initial sends before the loop still
// throw. A unit test cannot inject a sendto failure at that exact point in a portable way. The addresses that fail
// every time (an unroutable destination, a broadcast without SO_BROADCAST) fail on the first send too, which is the
// one that throws. The case cannot be staged without a syscall shim. The reason is in a comment at the tick, and
// this note marks the boundary of what the tests cover.

// The "who still owes us an answer" set both bootstrap loops recompute on every retransmit tick. Rootless: pure
// set arithmetic, no socket.
//
// The 0 sentinel is load-bearing. A discovery peer list contains this process's own entry, which must never be
// sent to. `endpoint_key` packs the port into its low 16 bits and a bound port is never 0: `parse_endpoint` and
// `Commpass::init` both refuse it. So 0 cannot collide with a real peer's key.
TEST(BootstrapRetransmit, UnansweredPositionsSkipsSelfAndAnsweredPeers) {
  const std::uint64_t first_key = system::endpoint_key(net::IpAddress("10.0.0.1"), PORT_P1);
  const std::uint64_t second_key = system::endpoint_key(net::IpAddress("10.0.0.1"), PORT_P2);
  const std::uint64_t third_key = system::endpoint_key(net::IpAddress("10.0.0.2"), PORT_P1);
  // Position 2 is this process: the sentinel.
  const std::vector<std::uint64_t> keys{first_key, second_key, 0, third_key};

  // Nobody has answered: every real peer is re-sent to, self is not.
  EXPECT_EQ(system::unanswered_positions(keys, {}), (std::vector<std::size_t>{0, 1, 3}));

  // One answered: only the rest.
  EXPECT_EQ(system::unanswered_positions(keys, {second_key}), (std::vector<std::size_t>{0, 3}));

  // All answered: nothing to re-send, which is what ends the loop.
  EXPECT_TRUE(system::unanswered_positions(keys, {first_key, second_key, third_key}).empty());

  // A key we never sent to (a foreign answer) does not mark anyone answered.
  EXPECT_EQ(system::unanswered_positions(keys, {system::endpoint_key(net::IpAddress("10.9.9.9"), 13300)}),
            (std::vector<std::size_t>{0, 1, 3}));

  // Degenerate inputs: an empty list, and a list that is only us.
  EXPECT_TRUE(system::unanswered_positions({}, {}).empty());
  EXPECT_TRUE(system::unanswered_positions(std::vector<std::uint64_t>{0}, {}).empty());
}

// The record's advertised port is checked against the source port, and its IP against the source IP. Without the
// IP check, a record with its own position and port (so the position cross-check passes) but another list entry's
// IP would be placed at that entry's position. The honest record of that entry would then sit beside it: two
// remotes at one position, none at the liar's. The three entries here share one port: two fake peers, one per
// loopback address, and this process.
TEST(MultiProcIdentity, ARecordAdvertisingAnotherListedIpIsDropped) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // Sorted by (IP, port): p1 = 127.0.0.1:13341 is position 0, self = 127.0.0.1:13342 is 1, p3 = 127.0.0.2:13341 is 2.
  const Datagram ip_liar =
      oob_datagram(net::OobPhase::DISCOVERY, 1,
                   test_support::record_of(
                       {.name = "liar", .ip = "127.0.0.2", .port = IP_LIAR_PORT_PEERS, .position = net::Position{0}}));
  const Datagram p1_honest = discovery_reply(IP_LIAR_PORT_PEERS, 1, net::Position{0});
  const Datagram p3_honest =
      oob_datagram(net::OobPhase::DISCOVERY, 1,
                   test_support::record_of(
                       {.name = "p3", .ip = "127.0.0.2", .port = IP_LIAR_PORT_PEERS, .position = net::Position{2}}));

  const auto fake_p1 = std::make_shared<FakeColocatedPeer>(IP_LIAR_PORT_PEERS,
                                                           std::vector<Datagram>{ip_liar, p1_honest}, 0, "127.0.0.1");
  const auto fake_p3 =
      std::make_shared<FakeColocatedPeer>(IP_LIAR_PORT_PEERS, std::vector<Datagram>{p3_honest}, 0, "127.0.0.2");

  struct Result {
    std::size_t remotes{0};
    bool p1_found{false};
    bool p3_found{false};
    std::string p1_ip;
    std::string p3_ip;
    std::string error;
  };

  const auto result = std::make_shared<Result>();

  const Commpass::RemoteNodesList peers{
      {"p1", "127.0.0.1:" + std::to_string(IP_LIAR_PORT_PEERS)},
      {"p2", "127.0.0.1:" + std::to_string(IP_LIAR_PORT_LOCAL)},
      {"p3", "127.0.0.2:" + std::to_string(IP_LIAR_PORT_PEERS)},
  };

  const bool finished = run_with_watchdog([peers, result, fake_p1, fake_p3] {
    try {
      Commpass instance = Commpass::init("lo", peers,
                                         {.backend = backends::Kind::UDP,
                                          .port = IP_LIAR_PORT_LOCAL,
                                          .bootstrap_timeout = std::chrono::milliseconds(5000)});

      result->remotes = instance.cluster().remotes().size();
      if (const auto *remote = instance.cluster().find_remote(net::Position{0}); remote != nullptr) {
        result->p1_found = true;
        result->p1_ip = remote->interface().default_ip().to_string();
      }
      if (const auto *remote = instance.cluster().find_remote(net::Position{2}); remote != nullptr) {
        result->p3_found = true;
        result->p3_ip = remote->interface().default_ip().to_string();
      }
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });
  fake_p1->stop();
  fake_p3->stop();

  ASSERT_TRUE(finished) << "discovery hung";
  EXPECT_TRUE(result->error.empty()) << result->error;
  EXPECT_EQ(result->remotes, 2U) << "one remote per position";
  EXPECT_TRUE(result->p1_found) << "the liar's own position must hold its honest record";
  EXPECT_EQ(result->p1_ip, "127.0.0.1");
  EXPECT_TRUE(result->p3_found);
  EXPECT_EQ(result->p3_ip, "127.0.0.2");
}

// Discovery must survive a lost hello. Without the retransmit the loop would send one datagram per peer and then
// block in recvfrom, and the watchdog would report the hang. One drop would strand the cluster for good. A hello is
// lost when a receive queue overflows or when it arrives before the peer has bound.
TEST(BootstrapRetransmit, DiscoverySurvivesADroppedHello) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // The twin swallows the first hello and answers the second: exactly one retransmit is what stands between this
  // test and a hang.
  const auto twin =
      std::make_shared<FakeColocatedPeer>(RETRY_PORT_P1, std::vector<Datagram>{discovery_reply(RETRY_PORT_P1)},
                                          /*drop_first=*/1);

  struct Result {
    std::size_t remotes{0};
    std::uint16_t remote_port{0};
    std::string error;
  };

  const auto result = std::make_shared<Result>();

  const Commpass::RemoteNodesList peers{
      {"p1", "127.0.0.1:" + std::to_string(RETRY_PORT_P1)},
      {"p2", "127.0.0.1:" + std::to_string(RETRY_PORT_P2)},
  };

  const bool finished = run_with_watchdog([peers, result, twin] {
    try {
      Commpass instance = Commpass::init("lo", peers, {.backend = backends::Kind::UDP, .port = RETRY_PORT_P2});
      result->remotes = instance.cluster().remotes().size();
      if (result->remotes == 1) {
        result->remote_port = instance.cluster().remotes().front().port();
      }
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });
  twin->stop();

  ASSERT_TRUE(finished) << "discovery never completed after ONE dropped hello: the loop still sends its initial "
                           "once and blocks, so any lost datagram strands the cluster";
  ASSERT_TRUE(result->error.empty()) << "init threw: " << result->error;
  EXPECT_EQ(result->remotes, 1U);
  EXPECT_EQ(result->remote_port, RETRY_PORT_P1);
  EXPECT_GE(twin->received(), 2U) << "the hello must have been re-sent, not just sent once";
}

// The same contract for the RDMA path's second bootstrap phase. The two phases run on the same port, and a peer
// still in discovery drops an exchange initial on the phase check. The sender must ask again.
TEST(BootstrapRetransmit, ExchangeSurvivesADroppedInitial) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const std::array<std::uint8_t, 4> reply_payload{1, 2, 3, 4};
  // One twin answers immediately, the other swallows its first initial. The round must still complete, and
  // complete with both peers.
  const auto twin_a = std::make_shared<FakeColocatedPeer>(
      RETRY_PORT_P1, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)});
  const auto twin_b = std::make_shared<FakeColocatedPeer>(
      RETRY_PORT_P2, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)},
      /*drop_first=*/1);

  const net::IpAddress host("127.0.0.1");
  const auto cluster = std::make_shared<system::Cluster>(std::string("lo"));
  cluster->local().set_port(RETRY_PORT_LOCAL);
  test_support::assign_positions(*cluster,
                                 {{.name = "p1", .ip = host.to_string(), .port = RETRY_PORT_P1},
                                  {.name = "p2", .ip = host.to_string(), .port = RETRY_PORT_P2}});
  cluster->add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, RETRY_PORT_P1));
  cluster->add_remote(register_test::make_remote(host, "p2", system::Role::MEMBER, RETRY_PORT_P2));

  struct Result {
    std::vector<std::uint16_t> callback_ports;
    std::string error;
  };

  auto result = std::make_shared<Result>();

  std::uint32_t outgoing = 0x2A2A2A2A;
  const bool finished = run_with_watchdog([cluster, result, outgoing] mutable {
    try {
      discovery::exchange(*cluster, mem::ViewBuffer::from(&outgoing),
                          [&](const system::RemoteSystem &peer, const mem::ViewBuffer &) {
                            result->callback_ports.push_back(peer.port());
                          });
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });

  twin_a->stop();
  twin_b->stop();

  ASSERT_TRUE(finished) << "exchange_data never completed after ONE dropped initial: it still sends once and blocks";
  ASSERT_TRUE(result->error.empty()) << "exchange_data threw: " << result->error;

  // Exactly once per peer: the retransmit must not fire the user callback twice for the twin that answered the
  // first time. The UC context relies on it: its callback connects a queue pair, and a second `ibv_modify_qp` on a
  // connected one fails.
  ASSERT_EQ(result->callback_ports.size(), 2U);
  std::ranges::sort(result->callback_ports);
  EXPECT_EQ(result->callback_ports[0], RETRY_PORT_P1);
  EXPECT_EQ(result->callback_ports[1], RETRY_PORT_P2);
  EXPECT_GE(twin_b->received(), 2U) << "the initial must have been re-sent to the peer that stayed silent";
}

// A retransmit that waits for an idle socket never fires on a busy cluster. Every peer is re-sending too, so the
// socket keeps waking with their traffic and never reports a timeout. The process that stops asking is then the
// one everyone else waits for.
//
// Here the flood is foreign traffic (an endpoint the cluster does not know), which the loop reads and drops. It
// keeps the loop awake and changes nothing else.
TEST(BootstrapRetransmit, ExchangeRetransmitsWhileTheSocketIsBusy) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const std::array<std::uint8_t, 4> reply_payload{1, 2, 3, 4};
  const auto twin_a = std::make_shared<FakeColocatedPeer>(
      BUSY_PORT_P1, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)});
  // Withholds its first answer: only a re-sent initial gets one.
  const auto twin_b = std::make_shared<FakeColocatedPeer>(
      BUSY_PORT_P2, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)},
      /*drop_first=*/1);

  // The flood: a stranger hammering this process's port so recvfrom keeps returning data.
  const auto noise_stop = std::make_shared<std::atomic<bool>>(false);
  std::thread noise([noise_stop] {
    const net::Socket noisy(AF_INET, SOCK_DGRAM, 0);
    noisy.bind(BUSY_PORT_NOISE);

    struct sockaddr_in target{};
    target.sin_family = AF_INET;
    target.sin_port = htons(BUSY_PORT_LOCAL);
    target.sin_addr.s_addr = net::IpAddress("127.0.0.1").get_network_u32();

    const std::array<std::uint8_t, 24> junk{};
    while (!noise_stop->load()) {
      (void) ::sendto(noisy.fd(), junk.data(), junk.size(), 0, reinterpret_cast<struct sockaddr *>(&target),
                      sizeof(target));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  const net::IpAddress host("127.0.0.1");
  const auto cluster = std::make_shared<system::Cluster>(std::string("lo"));
  cluster->local().set_port(BUSY_PORT_LOCAL);
  test_support::assign_positions(*cluster,
                                 {{.name = "p1", .ip = host.to_string(), .port = BUSY_PORT_P1},
                                  {.name = "p2", .ip = host.to_string(), .port = BUSY_PORT_P2}});
  cluster->add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, BUSY_PORT_P1));
  cluster->add_remote(register_test::make_remote(host, "p2", system::Role::MEMBER, BUSY_PORT_P2));

  struct Result {
    std::size_t callbacks{0};
    std::string error;
  };

  auto result = std::make_shared<Result>();

  std::uint32_t outgoing = 0x2A2A2A2A;
  const bool finished = run_with_watchdog([cluster, result, outgoing] mutable {
    try {
      discovery::exchange(*cluster, mem::ViewBuffer::from(&outgoing),
                          [&](const system::RemoteSystem &, const mem::ViewBuffer &) { ++result->callbacks; });
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });

  noise_stop->store(true);
  noise.join();
  twin_a->stop();
  twin_b->stop();

  ASSERT_TRUE(finished) << "exchange_data never completed under a flood: the retransmit is idle-driven, so a socket "
                           "kept busy by other traffic never re-sends and the withheld answer is never asked for again";
  ASSERT_TRUE(result->error.empty()) << "exchange_data threw: " << result->error;
  EXPECT_EQ(result->callbacks, 2U);
  EXPECT_GE(twin_b->received(), 2U) << "the initial must have been re-sent despite the flood";
}

// The other half of the retransmit: a process in the EXCHANGE phase must still answer a DISCOVERY hello.
//
// Re-sending alone cannot fix this. A process that has left discovery is never reached by that loop again, so a
// peer still in it re-sends its hello into silence. Meanwhile everyone already in the exchange waits for the
// exchange initial that peer sends only once its discovery finishes. The cluster is then split for good: some
// processes block in the exchange, the others stay in discovery, and none makes progress.
TEST(BootstrapRetransmit, ExchangeAnswersALateDiscoveryHello) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // A raw socket standing in for the peer still stuck in discovery: it never answers the exchange, it only asks.
  net::Socket straggler(AF_INET, SOCK_DGRAM, 0);
  straggler.bind(LATE_PORT_PEER);
  straggler.set_receive_timeout(std::chrono::seconds(5));

  const net::IpAddress host("127.0.0.1");
  const auto cluster = std::make_shared<system::Cluster>(std::string("lo"));
  cluster->local().set_port(LATE_PORT_LOCAL);
  test_support::assign_positions(*cluster, {{.name = "p1", .ip = host.to_string(), .port = LATE_PORT_PEER}});
  cluster->add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, LATE_PORT_PEER));

  // Built before the exchange starts. discovery_reply() constructs a LocalSystem and its record, which asks the
  // kernel whether it loads XDP programs and takes time. The exchange retransmit would queue a dozen initials in
  // the straggler's socket meanwhile. The hello's content does not depend on the exchange.
  const Datagram hello = discovery_reply(LATE_PORT_PEER, /*flag=*/0);

  const auto error = std::make_shared<std::string>();
  std::uint32_t outgoing = 0x2A2A2A2A;
  const auto done = std::make_shared<std::promise<void>>();
  const auto future = done->get_future();

  std::thread([cluster, error, done, outgoing] mutable {
    try {
      discovery::exchange(*cluster, mem::ViewBuffer::from(&outgoing),
                          [](const system::RemoteSystem &, const mem::ViewBuffer &) {});
    } catch (const std::exception &e) {
      *error = e.what();
    }
    done->set_value();
  }).detach();

  const auto receive_one = [&](Datagram &out) {
    std::array<std::uint8_t, 256> scratch{};
    struct sockaddr_in from{};
    socklen_t from_length = sizeof(from);
    const ssize_t received_bytes = ::recvfrom(straggler.fd(), scratch.data(), scratch.size(), 0,
                                              reinterpret_cast<struct sockaddr *>(&from), &from_length);
    if (received_bytes <= 0) {
      return false;
    }

    out.assign(scratch.begin(), scratch.begin() + received_bytes);
    return true;
  };

  // 1. The exchange initial reaches the straggler, which is a known peer.
  Datagram first;
  ASSERT_TRUE(receive_one(first)) << "exchange_data never sent its initial";

  // 2. The straggler is still in discovery, so it asks. A real one asks over and over; one hello is enough to pin
  //    the contract.
  struct sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_port = htons(LATE_PORT_LOCAL);
  target.sin_addr.s_addr = host.get_network_u32();
  ASSERT_NE(::sendto(straggler.fd(), hello.data(), hello.size(), 0, reinterpret_cast<struct sockaddr *>(&target),
                     sizeof(target)),
            -1);

  // 3. The answer must come back in the DISCOVERY phase, as a reply (flag=1, so the straggler does not answer it
  //    again), carrying a full record.
  // Awaited for a time, not for a count of datagrams. Every exchange initial the retransmit sends meanwhile is one
  // datagram to skip, and how many there are is the host's speed, not the contract. The socket's 5 s receive
  // timeout ends a wait with no answer at all.
  bool answered = false;
  const auto answer_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!answered && std::chrono::steady_clock::now() < answer_deadline) {
    Datagram got;
    if (!receive_one(got)) {
      break;
    }
    if (got.size() != net::OOB_HEADER_SIZE + system::DiscoveryRecord::SIZE) {
      continue;
    }

    net::OobHeader header{};
    std::memcpy(&header, got.data(), net::OOB_HEADER_SIZE);
    if (!net::oob_header_accept(header, net::OobPhase::DISCOVERY)) {
      continue;
    }

    EXPECT_EQ(header.flag, 1) << "the answer must be a reply, or the straggler would answer it back";
    // It must be a usable record: the straggler's own guard drops one whose advertised port differs from the source
    // port it arrived from.
    const auto record = system::DiscoveryRecord::read(std::span<const std::uint8_t, system::DiscoveryRecord::SIZE>(
        got.data() + net::OOB_HEADER_SIZE, system::DiscoveryRecord::SIZE));
    EXPECT_EQ(record.port, LATE_PORT_LOCAL)
        << "the record must advertise the port it was sent from, or discovery drops it";
    answered = true;
  }

  EXPECT_TRUE(answered) << "a peer in exchange_data ignored a DISCOVERY hello: the straggler that sent it can never "
                           "finish discovery, and this process can never get its exchange answer -- the deadlock";

  // Let the round finish so the detached thread does not outlive the test.
  const std::array<std::uint8_t, 4> reply_payload{1, 2, 3, 4};
  const Datagram exchange_reply = oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload);
  (void) ::sendto(straggler.fd(), exchange_reply.data(), exchange_reply.size(), 0,
                  reinterpret_cast<struct sockaddr *>(&target), sizeof(target));
  EXPECT_EQ(future.wait_for(std::chrono::seconds(20)), std::future_status::ready)
      << "exchange_data did not complete after its peer answered";
  EXPECT_TRUE(error->empty()) << "exchange_data threw: " << *error;
}

// `discovery::exchange`, the OOB round the RDMA contexts run after discovery, against two co-hosted twins. No RDMA
// hardware is involved: the exchange is plain UDP, so the whole contract of port, dedup and resolution is reachable
// here.
//
// The three regressions it pins:
//   - a fixed per-host exchange port: two processes on one host would collide on the bind (here the round runs on
//     the local identity port),
//   - an IP-keyed dedup: both twins count as one, so the answered set never reaches remotes().size() and the loop
//     spins in recvfrom forever,
//   - IP-keyed sender resolution: both twins resolve to the same remote.
TEST(MultiProcIdentity, ExchangeDataCompletesWithColocatedTwins) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // Each twin answers with a 4-byte payload, the shape a UD QPN exchange uses.
  const std::array<std::uint8_t, 4> reply_payload{1, 2, 3, 4};
  const auto twin_a = std::make_shared<FakeColocatedPeer>(
      PORT_P1, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)});
  const auto twin_b = std::make_shared<FakeColocatedPeer>(
      PORT_P2, std::vector<Datagram>{oob_datagram(net::OobPhase::EXCHANGE, 1, reply_payload)});

  const net::IpAddress host("127.0.0.1");
  const auto cluster = std::make_shared<system::Cluster>(std::string("lo"));
  // A third port for this process: the identity port this round must bind.
  cluster->local().set_port(PORT_LOCAL);
  test_support::assign_positions(*cluster,
                                 {{.name = "p1", .ip = host.to_string(), .port = PORT_P1},
                                  {.name = "p2", .ip = host.to_string(), .port = PORT_P2}});
  cluster->add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, PORT_P1));
  cluster->add_remote(register_test::make_remote(host, "p2", system::Role::MEMBER, PORT_P2));

  struct Result {
    std::vector<std::uint16_t> callback_ports;
    std::string error;
  };

  auto result = std::make_shared<Result>();

  std::uint32_t outgoing = 0x2A2A2A2A;
  const bool finished = run_with_watchdog([cluster, result, outgoing] mutable {
    try {
      discovery::exchange(*cluster, mem::ViewBuffer::from(&outgoing),
                          [&](const system::RemoteSystem &peer, const mem::ViewBuffer &) {
                            result->callback_ports.push_back(peer.port());
                          });
    } catch (const std::exception &e) {
      result->error = e.what();
    }
  });

  twin_a->stop();
  twin_b->stop();

  ASSERT_TRUE(finished) << "exchange_data never completed: an IP-keyed dedup counts the two co-hosted twins as one, "
                           "so its loop can never reach remotes().size()";
  ASSERT_TRUE(result->error.empty()) << "exchange_data threw: " << result->error;

  ASSERT_EQ(result->callback_ports.size(), 2U) << "the callback must fire exactly once per PROCESS";
  std::ranges::sort(result->callback_ports);
  EXPECT_EQ(result->callback_ports[0], PORT_P1);
  EXPECT_EQ(result->callback_ports[1], PORT_P2);
}

// ---------------------------------------------------------------------------
// (g) the bootstrap deadline: Options::bootstrap_timeout
// ---------------------------------------------------------------------------

// The arithmetic both loops share, rootless. nullopt is "wait forever", the default. A value is an instant
// measured from the moment that loop started: per round, never cumulative. The message names the peers that never
// answered.
TEST(BootstrapDeadline, DeadlineArithmeticAndMessage) {
  const auto start = std::chrono::steady_clock::now();

  EXPECT_FALSE(system::bootstrap_deadline(std::nullopt, start).has_value())
      << "no timeout configured must stay a wait-forever loop";

  const auto deadline = system::bootstrap_deadline(std::chrono::milliseconds(300), start);
  ASSERT_TRUE(deadline.has_value());
  EXPECT_EQ(*deadline, start + std::chrono::milliseconds(300));

  // Per loop, not cumulative: a second round starting later gets the whole budget again, measured from its own
  // start.
  const auto later = start + std::chrono::seconds(5);
  EXPECT_EQ(*system::bootstrap_deadline(std::chrono::milliseconds(300), later), later + std::chrono::milliseconds(300));

  // The message: the budget that expired, and every pending peer as name(ip:port). The port is included because
  // two peers can share an IP.
  const std::vector<system::Peer> pending{
      {.name = "p1", .endpoint = {net::IpAddress("10.0.0.1"), PORT_P1}, .is_self = false},
      {.name = "p2", .endpoint = {net::IpAddress("10.0.0.1"), PORT_P2}, .is_self = false},
  };
  EXPECT_EQ(system::bootstrap_timeout_message(std::chrono::milliseconds(300), pending),
            "Bootstrap timed out after 300 ms: still missing p1(10.0.0.1:13300), p2(10.0.0.1:13301)");
  EXPECT_EQ(system::bootstrap_timeout_message(std::chrono::milliseconds(1500),
                                              std::span<const system::Peer>(pending).first(1)),
            "Bootstrap timed out after 1500 ms: still missing p1(10.0.0.1:13300)");
}

// A listed peer that never answers must not hang init forever. With a deadline init fails, and the failure names
// the peer: a bootstrap that gives up is almost always a peer-list or firewall problem.
TEST(BootstrapDeadline, DiscoveryGivesUpAndNamesTheSilentPeer) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // Bound, so the hellos are absorbed and not answered by an ICMP port unreachable, but it never replies. An empty
  // reply list is the whole rig.
  const auto silent = std::make_shared<FakeColocatedPeer>(DEADLINE_PORT_SILENT, std::vector<Datagram>{});

  const auto error = std::make_shared<std::string>();
  const Commpass::RemoteNodesList peers{
      {"ghost", "127.0.0.1:" + std::to_string(DEADLINE_PORT_SILENT)},
      {"me", "127.0.0.1:" + std::to_string(DEADLINE_PORT_LOCAL)},
  };

  const bool finished = run_with_watchdog([peers, error, silent] {
    try {
      (void) Commpass::init(
          "lo", peers,
          {.backend = backends::Kind::UDP, .port = DEADLINE_PORT_LOCAL, .bootstrap_timeout = SHORT_DEADLINE});
      *error = "<no throw>";
    } catch (const std::exception &e) {
      *error = e.what();
    }
  });
  silent->stop();

  ASSERT_TRUE(finished) << "the deadline did not fire: discovery is still waiting forever";
  EXPECT_EQ(*error,
            "Bootstrap timed out after 300 ms: still missing ghost(127.0.0.1:" + std::to_string(DEADLINE_PORT_SILENT)
                + ")")
      << "the message must name the peer that never answered, with its port";
  EXPECT_GE(silent->received(), 2U) << "it must have asked again before giving up";
}

// The default is to wait: with no deadline configured the loop waits, however long it takes. The test shows the
// loop still running well past SHORT_DEADLINE, then completes it by hand. If the option ever got an implicit
// default, this test would see the throw instead.
TEST(BootstrapDeadline, DiscoveryWithoutADeadlineStillWaitsForever) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  // A raw socket standing in for a peer that is slow to start: it absorbs the hellos and answers only when this
  // test tells it to.
  const net::Socket slow_peer(AF_INET, SOCK_DGRAM, 0);
  slow_peer.bind(FOREVER_PORT_SILENT);

  struct Result {
    std::size_t remotes{0};
    std::string error;
  };

  const auto result = std::make_shared<Result>();
  const auto done = std::make_shared<std::promise<void>>();
  const auto future = done->get_future();

  const Commpass::RemoteNodesList peers{
      {"slow", "127.0.0.1:" + std::to_string(FOREVER_PORT_SILENT)},
      {"me", "127.0.0.1:" + std::to_string(FOREVER_PORT_LOCAL)},
  };

  std::thread([peers, result, done] {
    try {
      Commpass instance = Commpass::init("lo", peers, {.backend = backends::Kind::UDP, .port = FOREVER_PORT_LOCAL});
      result->remotes = instance.cluster().remotes().size();
    } catch (const std::exception &e) {
      result->error = e.what();
    }
    done->set_value();
  }).detach();

  // Well past SHORT_DEADLINE and past several retransmit ticks: still waiting, and in particular not throwing.
  EXPECT_EQ(future.wait_for(std::chrono::milliseconds(500)), std::future_status::timeout)
      << "a nullopt bootstrap_timeout must not bound the loop (error so far: " << result->error << ")";

  // Now answer, exactly as the peer would have once it finished starting.
  const Datagram reply = discovery_reply(FOREVER_PORT_SILENT);
  struct sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_port = htons(FOREVER_PORT_LOCAL);
  target.sin_addr.s_addr = net::IpAddress("127.0.0.1").get_network_u32();
  ASSERT_NE(::sendto(slow_peer.fd(), reply.data(), reply.size(), 0, reinterpret_cast<struct sockaddr *>(&target),
                     sizeof(target)),
            -1);

  ASSERT_EQ(future.wait_for(std::chrono::seconds(20)), std::future_status::ready)
      << "discovery did not complete after the slow peer finally answered";
  EXPECT_TRUE(result->error.empty()) << "init threw: " << result->error;
  EXPECT_EQ(result->remotes, 1U);
}

// The other half of the option: the same budget bounds one `discovery::exchange` round. It reaches the round
// through the Cluster (set once at init from Options::bootstrap_timeout), because the RDMA contexts that call it
// never see the Options.
TEST(BootstrapDeadline, ExchangeGivesUpAndNamesTheSilentPeer) {
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const auto silent = std::make_shared<FakeColocatedPeer>(DEADLINE_PORT_EXCHANGE_SILENT, std::vector<Datagram>{});

  const net::IpAddress host("127.0.0.1");
  const auto cluster = std::make_shared<system::Cluster>(std::string("lo"));
  cluster->local().set_port(DEADLINE_PORT_EXCHANGE_LOCAL);
  test_support::assign_positions(*cluster,
                                 {{.name = "p1", .ip = host.to_string(), .port = DEADLINE_PORT_EXCHANGE_SILENT}});
  cluster->add_remote(register_test::make_remote(host, "p1", system::Role::MEMBER, DEADLINE_PORT_EXCHANGE_SILENT));
  EXPECT_FALSE(cluster->bootstrap_timeout().has_value()) << "wait-forever is the default here too";
  cluster->set_bootstrap_timeout(SHORT_DEADLINE);

  const auto error = std::make_shared<std::string>();
  std::uint32_t outgoing = 0x2A2A2A2A;
  const bool finished = run_with_watchdog([cluster, error, outgoing] mutable {
    try {
      discovery::exchange(*cluster, mem::ViewBuffer::from(&outgoing),
                          [](const system::RemoteSystem &, const mem::ViewBuffer &) {});
      *error = "<no throw>";
    } catch (const std::exception &e) {
      *error = e.what();
    }
  });
  silent->stop();

  ASSERT_TRUE(finished) << "the deadline did not fire: exchange_data is still waiting forever";
  EXPECT_EQ(*error,
            "Bootstrap timed out after 300 ms: still missing p1(127.0.0.1:"
                + std::to_string(DEADLINE_PORT_EXCHANGE_SILENT) + ")");
  EXPECT_GE(silent->received(), 2U) << "it must have re-sent its initial before giving up";
}
