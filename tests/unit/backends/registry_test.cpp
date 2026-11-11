#include "backends/registry.h"
#include "peers.h"
#include "system/record.h"
#include "utils/constants.h"
#include "utils/error.h"
#include "utils/fnv.h"

#include <array>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace commpass;
using backends::Kind;

// A record from the builder advertises no XDP mode and no RDMA port: a node
// that supports UDP and nothing else.
static system::RemoteSystem plain(const char *name, const char *address, std::uint16_t port = constants::DEFAULT_PORT) {
  return test_support::make_remote({.name = name, .ip = address, .port = port});
}

// A kind is a value over its name's 32-bit FNV-1a, so a backend the core never
// heard of has an id without an enumerator. The three shipped names keep their
// constants.
TEST(Registry, TheKindIsTheNamesHash) {
  EXPECT_EQ(Kind::UDP.id, utils::fnv1a_32("UDP"));
  EXPECT_EQ(Kind("AF_XDP"), Kind::AFXDP);
  EXPECT_EQ(Kind::from_id(Kind::RDMA.id), Kind::RDMA);
  EXPECT_NE(Kind("UDP"), Kind("udp")) << "the name is the contract, case included";
  EXPECT_EQ(backends::to_string(Kind::RDMA), "RDMA");
  EXPECT_EQ(backends::to_string(Kind("NOPE")).substr(0, 5), "kind#") << "an unregistered kind prints its id";
}

TEST(Registry, FindResolvesARegisteredName) {
  backends::Registry registry;
  backends::register_builtin_backends(registry);
  EXPECT_EQ(registry.find("AF_XDP"), Kind::AFXDP);
  EXPECT_EQ(registry.find("afxdp"), std::nullopt) << "the table knows the registered spelling only";
  EXPECT_EQ(registry.find("IO_URING"), std::nullopt)
      << "the shipped three alone, until a program adds a backend (the io_uring test does, in the process table)";
}

// An entry copied under a new name, or two names on one id, would let a mixed
// cluster mis-select; the table refuses it naming both.
TEST(Registry, AnEntryWhoseNameDisagreesWithItsKindIsRefused) {
  backends::Registry registry;
  const backends::Entry copy{
      .kind = Kind::UDP,
      .name = "COPY",
      .one_process_per_host = false,
      .supported = [](const system::System &) { return true; },
      .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
      .make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> { return nullptr; }};

  try {
    registry.add(copy);
    FAIL() << "a name that does not hash to the entry's kind";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
    const std::string what = error.what();
    EXPECT_NE(what.find("COPY"), std::string::npos) << what;
    EXPECT_NE(what.find("UDP"), std::string::npos) << what;
  }

  EXPECT_TRUE(registry.entries().empty());
}

// Once an instance exists its record's ids are on the wire. A registration after the seal throws `LogicError`
// (`bad-argument`) with the entry's name and adds nothing.
TEST(Registry, AnAddAfterTheSealIsRefused) {
  backends::Registry registry;
  backends::register_builtin_backends(registry);
  EXPECT_FALSE(registry.sealed());
  registry.seal();
  EXPECT_TRUE(registry.sealed());

  const backends::Entry late{
      .kind = Kind("LATE"),
      .name = "LATE",
      .one_process_per_host = false,
      .supported = [](const system::System &) { return true; },
      .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
      .make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> { return nullptr; }};

  try {
    registry.add(late);
    FAIL() << "an add after the seal";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
    EXPECT_NE(std::string(error.what()).find("LATE"), std::string::npos) << error.what();
  }

  EXPECT_EQ(registry.entries().size(), 3U);
}

// The plug-in seam: a kind the core does not know is registered by the
// program, found by name and chosen by the table.
TEST(Registry, AProgramRegistersAKindTheCoreDoesNotKnow) {
  backends::Registry registry;
  backends::register_builtin_backends(registry);
  registry.add({.kind = Kind("TEST"),
                .name = "TEST",
                .one_process_per_host = false,
                .supported = [](const system::System &) { return true; },
                .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
                .make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> {
                  throw LogicError(ErrorCode::INTERNAL, "not built in this test");
                }});

  EXPECT_EQ(registry.entries().back().name, "TEST");
  EXPECT_EQ(registry.find("TEST"), Kind("TEST"));

  const system::RemoteSystem local = plain("me", "10.0.0.1");
  std::vector<system::RemoteSystem> remotes;
  remotes.push_back(plain("n", "10.0.0.2"));
  EXPECT_EQ(registry.choose(local, remotes, Kind("TEST")), Kind("TEST"));
  EXPECT_EQ(registry.choose(local, remotes, std::nullopt), Kind::UDP)
      << "the priority order is the registration order: the shipped kinds first";
}

// A named backend no node can use throws `ConfigError` (`backend-unavailable`). The message names the kind and the
// registered ones, so the user reads which word to change.
TEST(Registry, ANamedBackendNoNodeCanUseIsRefusedByName) {
  backends::Registry registry;
  backends::register_builtin_backends(registry);
  registry.add(
      {.kind = Kind("TEST"),
       .name = "TEST",
       .one_process_per_host = false,
       .supported = [](const system::System &) { return false; },
       .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
       .make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> { return nullptr; }});

  const system::RemoteSystem local = plain("me", "10.0.0.1");
  std::vector<system::RemoteSystem> remotes;
  remotes.push_back(plain("n", "10.0.0.2"));
  try {
    (void) registry.choose(local, remotes, Kind("TEST"));
    FAIL() << "no node supports TEST";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BACKEND_UNAVAILABLE);
    const std::string what = error.what();
    EXPECT_NE(what.find("TEST"), std::string::npos) << what;
    EXPECT_NE(what.find("RDMA, AF_XDP, UDP, TEST"), std::string::npos)
        << what << " (the registered names, in the table's order)";
  }
}

TEST(Registry, TheBuiltinTableIsInPriorityOrder) {
  const auto &registry = backends::Registry::builtin();
  std::vector<Kind> order;
  for (const auto &entry : registry.entries()) {
    order.push_back(entry.kind);
  }

  ASSERT_GE(order.size(), 3U);
  // A program's backends come after the shipped three. The io_uring test registers one in this binary.
  order.erase(order.begin() + 3, order.end());
  EXPECT_EQ(order, (std::vector<Kind>{Kind::RDMA, Kind::AFXDP, Kind::UDP}));

  EXPECT_EQ(registry.entry(Kind::AFXDP).name, "AF_XDP");
  EXPECT_FALSE(registry.entry(Kind::AFXDP).one_process_per_host)
      << "one process per queue set, decided from the records";
  EXPECT_FALSE(registry.entry(Kind::UDP).one_process_per_host);
  EXPECT_FALSE(registry.entry(Kind::RDMA).one_process_per_host);
}

TEST(Registry, SupportFollowsTheRecord) {
  const system::RemoteSystem node = plain("n", "10.0.0.2");
  const auto &registry = backends::Registry::builtin();
  EXPECT_TRUE(registry.supported(Kind::UDP, node));
  EXPECT_FALSE(registry.supported(Kind::AFXDP, node));
  EXPECT_FALSE(registry.supported(Kind::RDMA, node));
}

TEST(Registry, ChoosesTheFirstBackendEveryNodeSupports) {
  const system::RemoteSystem local = plain("me", "10.0.0.1");
  std::vector<system::RemoteSystem> remotes;
  remotes.push_back(plain("n", "10.0.0.2"));
  const auto &registry = backends::Registry::builtin();

  EXPECT_EQ(registry.choose(local, remotes, std::nullopt), Kind::UDP);
  EXPECT_EQ(registry.choose(local, remotes, Kind::UDP), Kind::UDP);
  EXPECT_THROW((void) registry.choose(local, remotes, Kind::RDMA),
               commpass::ConfigError);  // "not usable by every node of the cluster"
}

// The frames carry the process's port and the peer's, so any port is
// addressable. An AF_XDP socket owns the queue it is bound to. Two records of
// one host are addressable only when both carry a steered queue set and the
// sets are disjoint: one process per queue set. A record without the set
// counts as unsteered. Distinct hosts need nothing, whatever the ports.
TEST(Registry, AfxdpAddressesOneProcessPerQueueSet) {
  const system::RemoteSystem local = plain("me", "10.0.0.1");
  const auto &afxdp = backends::Registry::builtin().entry(Kind::AFXDP);
  const auto twin = [](const char *name, std::uint16_t port, std::uint64_t mask, bool steered,
                       const char *address = "10.0.0.2") {
    system::RemoteSystem remote = plain(name, address, port);
    remote.set_afxdp_queues(mask, steered);
    return remote;
  };

  std::vector<system::RemoteSystem> steered_disjoint;
  steered_disjoint.push_back(twin("a", 13300, 0b01, true));
  steered_disjoint.push_back(twin("b", 13303, 0b10, true));
  EXPECT_TRUE(afxdp.addressable(local, steered_disjoint)) << "both steered, disjoint sets";

  std::vector<system::RemoteSystem> steered_same;
  steered_same.push_back(twin("a", 13300, 0b01, true));
  steered_same.push_back(twin("b", 13303, 0b01, true));
  EXPECT_FALSE(afxdp.addressable(local, steered_same)) << "the same queue twice";

  std::vector<system::RemoteSystem> one_unsteered;
  one_unsteered.push_back(twin("a", 13300, 0b01, true));
  one_unsteered.push_back(twin("b", 13303, 0b10, false));
  EXPECT_FALSE(afxdp.addressable(local, one_unsteered)) << "an unsteered set on a shared host";

  std::vector<system::RemoteSystem> without_sets;
  without_sets.push_back(plain("a", "10.0.0.2"));
  without_sets.push_back(plain("b", "10.0.0.2", 13303));
  EXPECT_FALSE(afxdp.addressable(local, without_sets)) << "no set in the record: unsteered";

  std::vector<system::RemoteSystem> distinct;
  distinct.push_back(plain("a", "10.0.0.2"));
  EXPECT_TRUE(afxdp.addressable(local, distinct));

  std::vector<system::RemoteSystem> odd_port;
  odd_port.push_back(plain("a", "10.0.0.2", 13303));
  EXPECT_TRUE(afxdp.addressable(local, odd_port)) << "a peer on another port: the frames carry it";
  EXPECT_TRUE(afxdp.addressable(plain("me", "10.0.0.1", 13303), distinct)) << "this process on another port too";

  // This node and a peer on this host: the same rule over the local set.
  std::vector<system::RemoteSystem> with_me;
  with_me.push_back(twin("a", 13303, 0b10, true, "10.0.0.1"));
  EXPECT_FALSE(afxdp.addressable(local, with_me)) << "this node carries no set yet";
  local.set_afxdp_queues(0b01, true);
  EXPECT_TRUE(afxdp.addressable(local, with_me)) << "this node steered on queue 0, the peer on queue 1";
  local.set_afxdp_queues(0b10, true);
  EXPECT_FALSE(afxdp.addressable(local, with_me)) << "both on queue 1";

  EXPECT_TRUE(backends::Registry::builtin().entry(Kind::UDP).addressable(local, without_sets));
}

// The automatic choice falls past AF_XDP for two colocated records without steering, and an explicit AF_XDP throws
// `ConfigError` (`backend-unavailable`).
TEST(Registry, TwoColocatedAfxdpRecordsWithoutSteeringFallToUdp) {
  const auto with_afxdp = [](const char *name, std::uint16_t port, std::uint64_t mask, bool steered,
                             const char *address = "10.0.0.2") {
    system::DiscoveryRecord record = test_support::record_struct({.name = name, .ip = address, .port = port});
    record.xdp_support = system::XdpSupport::SKB;
    // Both bits set: the record advertises XDP and the AF_XDP backend.
    record.backends = system::DiscoveryRecord::XDP_BIT | system::DiscoveryRecord::AF_XDP_BIT;

    std::array<std::uint8_t, system::DiscoveryRecord::SIZE> wire{};
    record.write(wire);
    system::RemoteSystem remote = system::DiscoveryRecord::read(wire).to_remote({});

    remote.set_name(name);
    remote.set_afxdp_queues(mask, steered);
    return remote;
  };

  const system::RemoteSystem local = with_afxdp("me", 13300, 0b1111, false, "10.0.0.1");
  std::vector<system::RemoteSystem> remotes;
  remotes.push_back(with_afxdp("a", 13300, 0b1111, false));
  remotes.push_back(with_afxdp("b", 13303, 0b1111, false));
  const backends::Registry &registry = backends::Registry::builtin();

  EXPECT_TRUE(registry.supported(Kind::AFXDP, remotes[0]))
      << "the records support AF_XDP: the cluster cannot address it";
  EXPECT_EQ(registry.choose(local, remotes, std::nullopt), Kind::UDP);

  try {
    (void) registry.choose(local, remotes, Kind::AFXDP);
    FAIL() << "two unsteered AF_XDP processes on one host";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BACKEND_UNAVAILABLE);
  }

  remotes[0].set_afxdp_queues(0b01, true);
  remotes[1].set_afxdp_queues(0b10, true);
  EXPECT_EQ(registry.choose(local, remotes, Kind::AFXDP), Kind::AFXDP) << "steered and disjoint: addressable";
}

// A kind the table does not hold throws `ConfigError` (`unknown-backend`) with its name. A second registration of
// the shipped three throws `LogicError` (`bad-argument`).
TEST(Registry, AnUnregisteredBackendIsRefusedByName) {
  const backends::Registry empty;
  try {
    (void) empty.entry(Kind::RDMA);
    FAIL() << "an empty registry knows no backend";
  } catch (const ConfigError &error) {
    EXPECT_EQ(error.code(), ErrorCode::UNKNOWN_BACKEND);
    EXPECT_NE(std::string(error.what()).find("RDMA"), std::string::npos) << error.what();
  }

  backends::Registry once;
  backends::register_builtin_backends(once);
  try {
    backends::register_builtin_backends(once);  // a backend is registered once
    FAIL() << "a second registration of the shipped three";
  } catch (const LogicError &error) {
    EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT)
        << "a program registering its backend twice is the program's error, not the library's";
    EXPECT_NE(std::string(error.what()).find("RDMA"), std::string::npos) << error.what();
  }
}

// An Entry with a null hook is refused at add, not called by usable() or
// make() later.
TEST(Registry, AnEntryWithANullHookIsRefusedAtAdd) {
  backends::Registry registry;
  const backends::Entry no_factory{
      .kind = Kind::UDP,
      .name = "UDP",
      .one_process_per_host = false,
      .supported = [](const system::System &) { return true; },
      .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
      .make = nullptr};
  EXPECT_THROW(registry.add(no_factory), commpass::LogicError);

  const backends::Entry no_probe{
      .kind = Kind::UDP,
      .name = "UDP",
      .one_process_per_host = false,
      .supported = nullptr,
      .addressable = [](const system::System &, std::span<const system::RemoteSystem>) { return true; },
      .make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> { return nullptr; }};
  EXPECT_THROW(registry.add(no_probe), commpass::LogicError);

  EXPECT_TRUE(registry.entries().empty());
}

// The refusal names the part that is missing, so the author of a new backend's
// row reads which hook they forgot.
TEST(Registry, AnIncompleteEntryNamesItsMissingPart) {
  const auto supported = [](const system::System &) {
    return true;
  };
  const auto addressable = [](const system::System &, std::span<const system::RemoteSystem>) {
    return true;
  };
  const auto make = [](const backends::BackendContext &) -> std::unique_ptr<backends::Backend> {
    return nullptr;
  };

  const auto refused_with = [](const backends::Entry &entry) {
    backends::Registry registry;
    try {
      registry.add(entry);
    } catch (const LogicError &error) {
      EXPECT_EQ(error.code(), ErrorCode::BAD_ARGUMENT);
      return std::string(error.what());
    }
    return std::string("accepted");
  };

  EXPECT_NE(refused_with({.kind = Kind::UDP,
                          .name = "",
                          .one_process_per_host = false,
                          .supported = supported,
                          .addressable = addressable,
                          .make = make})
                .find("no name"),
            std::string::npos);

  EXPECT_NE(refused_with({.kind = Kind::UDP,
                          .name = "UDP",
                          .one_process_per_host = false,
                          .supported = nullptr,
                          .addressable = addressable,
                          .make = make})
                .find("no supported probe"),
            std::string::npos);

  EXPECT_NE(refused_with({.kind = Kind::UDP,
                          .name = "UDP",
                          .one_process_per_host = false,
                          .supported = supported,
                          .addressable = nullptr,
                          .make = make})
                .find("no addressable rule"),
            std::string::npos);

  EXPECT_NE(refused_with({.kind = Kind::UDP,
                          .name = "UDP",
                          .one_process_per_host = false,
                          .supported = supported,
                          .addressable = addressable,
                          .make = nullptr})
                .find("no factory"),
            std::string::npos);
}
