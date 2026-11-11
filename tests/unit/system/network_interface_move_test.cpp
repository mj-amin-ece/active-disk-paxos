#include "system/nic/network_interface.h"
#include "utils/error.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <functional>
#include <gtest/gtest.h>
#include <string>
#include <utility>

using namespace commpass;

namespace {
// The message of the `LogicError` (`remote-interface`) that `call` throws, or a word for what it did instead.
std::string remote_refusal(const std::function<void()> &call) {
  try {
    call();
  } catch (const LogicError &error) {
    return error.code() == ErrorCode::REMOTE_INTERFACE ? error.what() : "another code";
  }
  return "no throw";
}

// The message of the `EnvironmentError` with the code `expected` that `call` throws, or a word for what it did instead.
std::string environment_refusal(ErrorCode expected, const std::function<void()> &call) {
  try {
    call();
  } catch (const EnvironmentError &error) {
    return error.code() == expected ? error.what() : "another code";
  }
  return "no throw";
}
}  // namespace

// A moved interface carries every field a remote one has, by construction and by assignment: the record's MAC, IP
// and XDP support, and no index. Both moves are the defaults: the facade owns the dispatcher, so the interface has
// no member that needs a move written by hand.
TEST(NetworkInterfaceMove, ConstructionAndAssignmentCarryEveryField) {
  system::NetworkInterface source = system::NetworkInterface::remote(
      net::MacAddress{1, 2, 3, 4, 5, 6}, net::IpAddress("10.0.0.9"), system::XdpSupport::SKB);
  source.set_rdma_atomic(true);
  source.set_ethernet_active(true);

  const system::NetworkInterface moved(std::move(source));
  EXPECT_EQ(moved.default_ip().to_string(), "10.0.0.9");
  EXPECT_EQ(moved.mac().to_string(), "1:2:3:4:5:6");  // ether_ntoa's spelling
  EXPECT_EQ(moved.xdp_support(), system::XdpSupport::SKB);
  EXPECT_TRUE(moved.is_rdma_atomic_supported());
  EXPECT_TRUE(moved.is_ethernet_active());
  EXPECT_FALSE(moved.local());

  system::NetworkInterface assigned =
      system::NetworkInterface::remote(net::MacAddress{}, net::IpAddress("10.0.0.3"), system::XdpSupport::NONE);
  assigned = system::NetworkInterface::remote(net::MacAddress{}, net::IpAddress("10.0.0.5"), system::XdpSupport::DRV);
  EXPECT_EQ(assigned.default_ip().to_string(), "10.0.0.5");
  EXPECT_EQ(assigned.xdp_support(), system::XdpSupport::DRV);
}

// The fabric a record line names is the RDMA port's link layer, not the hardware multicast flag. A software RoCE
// device (`rxe`) is Ethernet without the flag, and must print `fabric=roce`.
TEST(NetworkInterfaceFabric, TheLinkLayerIsNotTheMulticastFlag) {
  commpass::system::NetworkInterface interface("lo");
  interface.set_rdma_ethernet(true);
  interface.set_ethernet_active(false);
  EXPECT_TRUE(interface.is_rdma_ethernet()) << "a software RoCE port is Ethernet";
  EXPECT_FALSE(interface.is_ethernet_active()) << "and has no hardware multicast group";
}

// A name no interface of the host has throws `EnvironmentError` (`no-interface`) with the name in the message. The
// person who mistyped an interface reads which one the program asked for, not an index they never wrote.
TEST(NetworkInterfaceName, AnUnknownNameIsRefusedByCodeWithTheName) {
  try {
    const system::NetworkInterface interface("nosuch-if0");
    FAIL() << "an interface was described for a name the host does not have";
  } catch (const EnvironmentError &error) {
    EXPECT_EQ(error.code(), ErrorCode::NO_INTERFACE);
    EXPECT_NE(std::string(error.what()).find("nosuch-if0"), std::string::npos) << error.what();
  }
}

// Each call that needs the host throws `LogicError` (`remote-interface`) on a peer's interface. One sentence carries
// the words of the refused action, and each text is pinned whole.
TEST(NetworkInterfaceRemote, AHostCallThrowsWithTheWordsOfItsAction) {
  system::NetworkInterface remote = system::NetworkInterface::remote(
      net::MacAddress{1, 2, 3, 4, 5, 6}, net::IpAddress("10.0.0.9"), system::XdpSupport::SKB);
  const system::nic::Feature::Type ntuple = system::nic::Feature::Type::NTUPLE_FILTERS;

  EXPECT_EQ(remote_refusal([&] { remote.set_xdp_support(system::XdpSupport::DRV); }),
            "Cannot set XDP support of remote interface");
  EXPECT_EQ(remote_refusal([&] { (void) remote.add_ntuple(system::FlowType::UDP_V4, {}, {}, 0); }),
            "Cannot add ntuple to remote interface");
  EXPECT_EQ(remote_refusal([&] { remote.remove_ntuple(0); }), "Cannot remove an ntuple rule from a remote interface");
  EXPECT_EQ(remote_refusal([&] { (void) remote.ntuple_rule_action(0); }),
            "Cannot read an ntuple rule of a remote interface");
  EXPECT_EQ(remote_refusal([&] { (void) remote.ntuple_rule_count(); }),
            "Cannot count the ntuple rules of a remote interface");

  EXPECT_EQ(remote_refusal([&] { (void) remote.mtu(); }), "Cannot get MTU of remote interface");
  EXPECT_EQ(remote_refusal([&] { (void) remote.driver(); }), "Cannot get driver of remote interface");
  EXPECT_EQ(remote_refusal([&] { (void) remote.rx_queue_count(); }), "Cannot query the queues of a remote interface");
  EXPECT_EQ(remote_refusal([&] { remote.set_feature(ntuple, true); }), "Cannot set feature of remote interface");
}

// An ioctl the kernel refuses throws `EnvironmentError` (`interface-query`) with the interface, what could not be
// done and the system's error. Removing a rule needs CAP_NET_ADMIN, and the loopback has no rule for root to remove,
// so the kernel refuses either way.
TEST(NetworkInterfaceName, ARefusedIoctlNamesTheInterfaceAndTheSystemError) {
  const system::NetworkInterface loopback("lo");
  const std::string text = environment_refusal(ErrorCode::INTERFACE_QUERY, [&] { loopback.remove_ntuple(7); });

  const std::string shape = "lo: cannot remove the ntuple rule at 7: ";
  EXPECT_TRUE(text == shape + std::strerror(EPERM) || text == shape + std::strerror(EOPNOTSUPP)) << text;
}

// A name the host lacks is the first error a newcomer meets, so the message is a plain sentence with the name. The
// quick start and the troubleshooting page quote it, and a ctest entry over the `discover` example pins it too.
TEST(NetworkInterfaceName, AnUnknownNameIsNamedInAPlainSentence) {
  const std::string text =
      environment_refusal(ErrorCode::NO_INTERFACE, [] { const system::NetworkInterface interface("nosuch-if0"); });
  EXPECT_EQ(text, "no interface is named nosuch-if0");
}

// An index the host lacks has no name to give. The message carries the index, then the lookup's error.
TEST(NetworkInterfaceName, AnUnknownIndexGivesTheIndexAndTheErrorOfTheLookup) {
  const std::string text =
      environment_refusal(ErrorCode::NO_INTERFACE, [] { const system::NetworkInterface interface(INT_MAX); });
  EXPECT_EQ(text,
            "interface index " + std::to_string(INT_MAX)
                + ": cannot find the interface's name: " + std::strerror(ENXIO));
}
