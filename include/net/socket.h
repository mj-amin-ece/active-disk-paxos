#pragma once

#include "net/address/ip_address.h"
#include "utils/error.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fmt/format.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

/*
 * A socket as a resource (layer 2, net): the descriptor opened at construction and closed at destruction. The setters
 * the bootstrap loops and the UDP backend need are here: bind, bind to a device, broadcast, the receive timeout, the
 * kernel buffers. Nothing here knows the cluster: discovery and the backends do.
 */

namespace commpass::net {

/** The IPv4 socket address of `(ip_address, port)`, in network byte order: what `bind` and `sendto` take. */
[[nodiscard]] inline sockaddr_in socket_address(const IpAddress &ip_address, std::uint16_t port) noexcept {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htobe16(port);
  address.sin_addr.s_addr = ip_address.get_network_u32();
  return address;
}

/**
 * A socket's file descriptor as a resource: opened by the constructor, closed by the destructor. A copy duplicates
 * the descriptor; a move takes it and leaves the other socket without one.
 */
class Socket {
 private:
  /** The kernel's membership request: the group, any local address, the interface by index. */
  static ip_mreqn membership_of(const IpAddress &group, unsigned ifindex) noexcept {
    ip_mreqn request{};
    request.imr_multiaddr.s_addr = group.get_network_u32();
    request.imr_address.s_addr = INADDR_ANY;
    request.imr_ifindex = static_cast<int>(ifindex);
    return request;
  }

  // File descriptor of the socket.
  int m_fd;

 public:
  /**
   * Opens a socket; the three arguments are those of `socket(2)`.
   * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses to create the socket.
   */
  Socket(int domain, int type, int protocol) : m_fd(socket(domain, type, protocol)) {
    if (m_fd == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to create socket");
    }
  }

  /**
   * Duplicates `other`'s descriptor (`dup`). Both sockets then name one kernel socket, so an option set through
   * either holds for both.
   * \throws `EnvironmentError` (`socket-setup`) when the file descriptor cannot be duplicated.
   */
  Socket(const Socket &other) : m_fd(dup(other.m_fd)) {
    if (m_fd == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to duplicate socket");
    }
  }

  /** Takes `other`'s descriptor. `other` is left without one and closes nothing. */
  Socket(Socket &&other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }

  /** Closes the descriptor, when the socket still has one. */
  ~Socket() {
    if (m_fd != -1) {
      close(m_fd);
    }
  }

  /**
   * Binds the socket to `port` on `address`; any local address by default.
   * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses the bind.
   */
  void bind(std::uint16_t port, const net::IpAddress &address = net::IpAddress::ANY) const {
    struct sockaddr_in addr = socket_address(address, port);
    if (::bind(m_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to bind socket");
    }
  }

  /**
   * Bind the socket to the interface with the given index (SO_BINDTODEVICE).
   * The index, not the interface object: net/ sits below system/ in the include layers.
   * \param ifindex The interface index (`NetworkInterface::ifindex()`).
   * \throws `EnvironmentError` (`socket-setup`) when no interface has that index (an empty name
   *         would unbind, silently), or the option is refused.
   */
  void bind_to_device(unsigned ifindex) const {
    char name[IF_NAMESIZE]{};
    if (ifindex == 0 || if_indextoname(ifindex, name) == nullptr) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("Failed to bind socket to device: no interface has index {}", ifindex));
    }
    if (setsockopt(m_fd, SOL_SOCKET, SO_BINDTODEVICE, name, static_cast<socklen_t>(std::strlen(name))) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to bind socket to device");
    }
  }

  /** Whether this kernel lets an unprivileged process use SO_BINDTODEVICE (Linux >= 5.7): tried once on a throwaway
   * socket. */
  [[nodiscard]] static bool unprivileged_bind_to_device() noexcept;

  /** The file descriptor, or -1 after a move. The socket keeps owning it: the caller does not close it. */
  [[nodiscard]] int fd() const noexcept { return m_fd; }

  /**
   * Set whether the socket may send to a broadcast address (SO_BROADCAST): the UDP backend's `broadcast` needs it.
   * \throws `EnvironmentError` (`socket-setup`) when the option cannot be set.
   */
  void set_broadcast(bool active) const {
    int enabled = active ? 1 : 0;
    if (setsockopt(m_fd, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to set broadcast option");
    }
  }

  /**
   * Join `group` on the interface `ifindex` (IP_ADD_MEMBERSHIP), so the socket receives the group's datagrams that
   * arrive there (the UDP backend's multicast group).
   * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses (not a group address, an interface without
   * multicast).
   */
  void join_multicast(const IpAddress &group, unsigned ifindex) const {
    const ip_mreqn request = membership_of(group, ifindex);
    if (setsockopt(m_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("Failed to join the multicast group {} on interface {}: {}", group.to_string(),
                                         ifindex, std::strerror(errno)));
    }
  }

  /**
   * Leave `group` on the interface `ifindex` (IP_DROP_MEMBERSHIP).
   * \throws `EnvironmentError` (`socket-setup`) when the kernel refuses (not a member).
   */
  void leave_multicast(const IpAddress &group, unsigned ifindex) const {
    const ip_mreqn request = membership_of(group, ifindex);
    if (setsockopt(m_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &request, sizeof(request)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("Failed to leave the multicast group {} on interface {}: {}",
                                         group.to_string(), ifindex, std::strerror(errno)));
    }
  }

  /**
   * Set the interface this socket's multicast datagrams leave by (IP_MULTICAST_IF).
   * \throws `EnvironmentError` (`socket-setup`) when the option cannot be set.
   */
  void set_multicast_interface(unsigned ifindex) const {
    const ip_mreqn request = membership_of(IpAddress::ANY, ifindex);
    if (setsockopt(m_fd, IPPROTO_IP, IP_MULTICAST_IF, &request, sizeof(request)) == -1) {
      throw EnvironmentError(
          ErrorCode::SOCKET_SETUP,
          fmt::format("Failed to set the multicast interface {}: {}", ifindex, std::strerror(errno)));
    }
  }

  /** Set whether this socket's own multicast datagrams are looped back to the host's members (IP_MULTICAST_LOOP).
   * \throws `EnvironmentError` (`socket-setup`) when the option cannot be set. */
  void set_multicast_loop(bool active) const {
    const int enabled = active ? 1 : 0;
    if (setsockopt(m_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &enabled, sizeof(enabled)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("Failed to set the multicast loop: {}", std::strerror(errno)));
    }
  }

  /**
   * Set the TTL of this socket's multicast datagrams (IP_MULTICAST_TTL; 1 keeps them on the link).
   * \throws `EnvironmentError` (`socket-setup`) when the option cannot be set.
   */
  void set_multicast_ttl(int hops) const {
    if (setsockopt(m_fd, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof(hops)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP,
                             fmt::format("Failed to set the multicast TTL: {}", std::strerror(errno)));
    }
  }

  /**
   * Bound how long a blocking receive waits before returning EAGAIN (SO_RCVTIMEO).
   *
   * What it buys the bootstrap loops is the chance to act on silence: an un-acknowledged handshake cannot tell a
   * slow peer from a lost datagram. Without a timeout it simply blocks forever on either. With one, the loop wakes
   * up and re-sends to whoever still owes it an answer.
   *
   * \param timeout how long to wait; must be positive
   * \throws `EnvironmentError` (`socket-setup`) when the option cannot be set.
   */
  void set_receive_timeout(std::chrono::microseconds timeout) const {
    const auto whole_seconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
    struct timeval wait{};
    wait.tv_sec = static_cast<time_t>(whole_seconds.count());
    wait.tv_usec = static_cast<suseconds_t>((timeout - whole_seconds).count());
    if (setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to set socket receive timeout");
    }
  }

  /**
   * Enlarges the kernel receive buffer. A large one lets the kernel queue a burst of inbound datagrams while the
   * loop's one thread is busy, where a small one drops them. A dropped datagram costs its sender a retransmission at
   * the application's level. SO_RCVBUFFORCE is tried first: it bypasses net.core.rmem_max and needs CAP_NET_ADMIN,
   * which a run as root has. The capped SO_RCVBUF is the fallback when unprivileged.
   *
   * \param bytes the requested size in bytes
   * \return the effective size read back from the kernel, which stores and reports twice the granted request. A
   *         value below `2 * bytes` therefore means net.core.rmem_max clamped the request.
   * \throws `EnvironmentError` (`socket-setup`) when neither option can be set, or the size cannot be read back.
   */
  int set_receive_buffer(int bytes) const {
    if (setsockopt(m_fd, SOL_SOCKET, SO_RCVBUFFORCE, &bytes, sizeof(bytes)) == -1
        && setsockopt(m_fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to set socket receive buffer");
    }
    return buffer_size_in_force(SO_RCVBUF);
  }

  /**
   * Enlarges the kernel send buffer: the egress counterpart of `set_receive_buffer`, which absorbs a sender's bursts.
   *
   * \param bytes the requested size in bytes
   * \return the effective size read back from the kernel, as `set_receive_buffer` returns it; the clamping sysctl is
   *         net.core.wmem_max.
   * \throws `EnvironmentError` (`socket-setup`) when neither option can be set, or the size cannot be read back.
   */
  int set_send_buffer(int bytes) const {
    if (setsockopt(m_fd, SOL_SOCKET, SO_SNDBUFFORCE, &bytes, sizeof(bytes)) == -1
        && setsockopt(m_fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to set socket send buffer");
    }
    return buffer_size_in_force(SO_SNDBUF);
  }

 private:
  /**
   * The kernel's view of a socket buffer size, for the setters' readback.
   * \throws `EnvironmentError` (`socket-setup`) when `getsockopt` fails.
   */
  [[nodiscard]] int buffer_size_in_force(int option) const {
    int effective = 0;
    socklen_t length = sizeof(effective);
    if (getsockopt(m_fd, SOL_SOCKET, option, &effective, &length) == -1) {
      throw EnvironmentError(ErrorCode::SOCKET_SETUP, "Failed to read back socket buffer size");
    }
    return effective;
  }
};

}  // namespace commpass::net
