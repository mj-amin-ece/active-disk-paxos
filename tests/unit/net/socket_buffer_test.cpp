#include "net/socket.h"
#include "privilege.h"
#include "utils/error.h"

#include <gtest/gtest.h>
#include <net/if.h>
#include <stdexcept>
#include <sys/socket.h>

// A UDP socket must absorb a burst of inbound datagrams while the loop's one thread is busy. A receive buffer that
// is too small drops them. So set_receive_buffer and set_send_buffer must grow the kernel's socket buffers.
namespace {
int socket_option(int fd, int option) {
  int value = 0;
  socklen_t length = sizeof(value);
  getsockopt(fd, SOL_SOCKET, option, &value, &length);
  return value;
}
}  // namespace

// The kernel default (net.core.rmem_default) is a tuning knob: on a tuned node it is 32 MB and an 8 MB request
// "grows" nothing. The test sets a small buffer first and grows from there, so it asserts the growth and not the
// host.
TEST(SocketBuffer, SetReceiveBufferGrows) {
  const commpass::net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  const int small = socket.set_receive_buffer(64 * 1024);
  const int effective = socket.set_receive_buffer(8 * 1024 * 1024);
  EXPECT_GT(effective, small);
  EXPECT_EQ(effective, socket_option(socket.fd(), SO_RCVBUF));
}

TEST(SocketBuffer, SetSendBufferGrows) {
  const commpass::net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  const int small = socket.set_send_buffer(64 * 1024);
  const int effective = socket.set_send_buffer(8 * 1024 * 1024);
  EXPECT_GT(effective, small);
  EXPECT_EQ(effective, socket_option(socket.fd(), SO_SNDBUF));
}

// A small request is under net.core.{r,w}mem_max everywhere, so it must be granted in full even on the
// unprivileged fallback path. The kernel stores (and reports) double the granted request, which is what the
// setters return.
TEST(SocketBuffer, SmallRequestGrantedInFull) {
  const commpass::net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  static constexpr int REQUEST = 64 * 1024;
  EXPECT_GE(socket.set_receive_buffer(REQUEST), 2 * REQUEST);
  EXPECT_GE(socket.set_send_buffer(REQUEST), 2 * REQUEST);
}

// bind_to_device takes an interface index (net/ does not include system/). 0 is "no interface" and SO_BINDTODEVICE
// with an empty name would unbind the socket. An index past every interface of the host names nothing either.
TEST(Socket, BindToAnUnknownIfindexIsRefused) {
  const commpass::net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  EXPECT_THROW(socket.bind_to_device(0), commpass::EnvironmentError);
  EXPECT_THROW(socket.bind_to_device(1U << 30), commpass::EnvironmentError);  // bit 30: an index no host has
}

TEST(Socket, BindToLoopbackByIndex) {
  const unsigned loopback = if_nametoindex("lo");
  ASSERT_NE(loopback, 0U);
  if (test_support::bind_to_device_needs_root()) {
    GTEST_SKIP() << test_support::BIND_TO_DEVICE_REASON;
  }

  const commpass::net::Socket socket(AF_INET, SOCK_DGRAM, 0);
  EXPECT_NO_THROW(socket.bind_to_device(loopback));
}
