#include "discovery/round.h"

#include "net/socket.h"
#include "system/record.h"
#include "utils/constants.h"
#include "utils/error.h"
#include "utils/logger.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <iterator>
#include <netinet/in.h>
#include <ranges>
#include <set>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

/*
 * The bootstrap round (layer 4, discovery): one retransmitting request-and-reply loop over this process's identity
 * port, run as discovery (the records) and as the exchange (the queue-pair handshakes). `RoundRun` is one run of it.
 * Its methods are the round's phases in the order `run` calls them. First the initial sends. Then, until every peer
 * is heard and confirmed, the deadline, the retransmit tick and each datagram. Then the leave grace and the warning.
 */

namespace commpass::discovery {

namespace {
/** The socket address of a peer's endpoint: where the round sends that peer's datagrams. */
sockaddr_in socket_address(const system::Endpoint &endpoint) {
  return net::socket_address(endpoint.ip, endpoint.port);
}

/** The (ip, port) a datagram came from, as the key every table of the round uses. \see system::endpoint_key */
std::uint64_t key_of(const sockaddr_in &source) {
  return system::endpoint_key(net::IpAddress::from_network_u32(source.sin_addr.s_addr),
                              static_cast<std::uint16_t>(ntohs(source.sin_port)));
}

std::size_t largest_outgoing(std::span<const RoundPeer> peers) {
  std::size_t largest = 0;
  for (const RoundPeer &peer : peers) {
    largest = std::max(largest, peer.outgoing.size());
  }
  return largest;
}

std::size_t largest_expected(std::span<const RoundPeer> peers) {
  std::size_t largest = 0;
  for (const RoundPeer &peer : peers) {
    largest = std::max(largest, peer.expected);
  }
  return largest;
}

/**
 * One run of a round: the socket on the identity port, the send and receive buffers, the peers keyed by their
 * (ip, port). The loop converges on three sets. A peer is heard (`m_heard`) once its payload is accepted. A peer has
 * confirmed (`m_confirmed`) once it replied to a hello of ours, so it holds our payload. A peer is replied to
 * (`m_replied`) once this node sent it a reply. The round is done when every peer is heard and confirmed, or heard
 * and the linger spent.
 */
class RoundRun {
 private:
  const Round &m_round;
  std::span<const RoundPeer> m_peers;
  const Accept &m_accept;
  net::Socket m_socket;
  // Keyed by the peer's (ip, port) pair, not by its IP alone. Two processes on one host share an IP, and an IP-keyed
  // table would let a co-hosted twin overwrite its sibling. \see system::endpoint_key
  std::unordered_map<std::uint64_t, std::size_t> m_index_of;
  std::vector<std::uint64_t> m_peer_keys;
  // The fixed header (magic, version, phase) is written once; only the `flag` byte changes between an initial
  // datagram and a reply. Sized for the largest payload across the peers.
  mem::OwnedBuffer m_send_buffer;
  // Sized for both shapes this loop can receive: the round's payload and a late DISCOVERY hello, which carries a
  // whole discovery record and may be the larger of the two. A buffer sized for the payload alone would truncate
  // the hello. The size check would then drop the datagram the late-hello answer exists for.
  mem::OwnedBuffer m_receive_buffer;
  std::set<std::uint64_t> m_heard;
  std::set<std::uint64_t> m_confirmed;
  std::set<std::uint64_t> m_replied;

  /** The ticks since the last peer was heard, while some have not confirmed. */
  std::size_t m_linger_ticks = 0;

  /** Consecutive ticks in which every send failed: a permanent failure would otherwise be a silent spin forever. */
  std::size_t m_failed_ticks = 0;
  std::chrono::steady_clock::time_point m_next_retransmit;

  /** When this run gives up: the whole budget of one round, measured from the run's start; nullopt waits forever.
   * \see system::bootstrap_deadline */
  std::optional<std::chrono::steady_clock::time_point> m_deadline;

 public:
  /**
   * The socket bound to the device and the identity port, the tables built, the buffers sized; nothing sent.
   * \throws `EnvironmentError` (`socket-setup`) when the port is busy (a UDP backend holds it) or the device refuses.
   */
  RoundRun(const Round &round, std::span<const RoundPeer> peers, const Accept &accept)
      : m_round(round), m_peers(peers), m_accept(accept), m_socket(AF_INET, SOCK_DGRAM, 0),
        m_send_buffer(net::OOB_HEADER_SIZE + largest_outgoing(peers)),
        m_receive_buffer(net::OOB_HEADER_SIZE + std::max(largest_expected(peers), system::DiscoveryRecord::SIZE)) {
    m_socket.bind_to_device(round.ifindex);
    // This process's identity port, the one its peers address it on, not a second well-known constant. A fixed
    // per-phase port is one port per host, so two co-hosted processes would collide on the bind; the identity port
    // is one per process by construction. The phase byte in the OobHeader keeps the two bootstrap phases apart on
    // the one port.
    //
    // The port must be free when this runs: discovery has closed its socket by then, and the only later callers
    // are the RDMA contexts, whose backend owns no UDP socket. Under a UDP backend the data socket holds it for the
    // instance's lifetime, and this bind throws "Failed to bind socket" at once, which is the intent.
    m_socket.bind(round.local_port, net::IpAddress::ANY);

    m_peer_keys.reserve(peers.size());
    for (std::size_t i = 0; i < peers.size(); ++i) {
      const std::uint64_t key = system::endpoint_key(peers[i].endpoint);
      m_index_of[key] = i;
      m_peer_keys.push_back(key);
    }

    // The header every datagram of this run starts with; a send changes its flag byte only.
    m_send_buffer.zero();
    const net::OobHeader header{
        .magic = net::OOB_MAGIC,
        .version = net::OOB_VERSION,
        .phase = static_cast<std::uint8_t>(round.phase),
        .flag = net::OOB_FLAG_INITIAL,
    };
    std::memcpy(m_send_buffer.data(), &header, net::OOB_HEADER_SIZE);
  }

  /** Runs the whole round, top to bottom: the phases below, with their throws (\see run_round). */
  void run() {
    send_initials();
    m_socket.set_receive_timeout(constants::BOOTSTRAP_RETRANSMIT);
    m_next_retransmit = std::chrono::steady_clock::now() + constants::BOOTSTRAP_RETRANSMIT;
    m_deadline = system::bootstrap_deadline(m_round.timeout, std::chrono::steady_clock::now());

    while (!done()) {
      sockaddr_in source{};
      socklen_t source_length = sizeof(source);
      // MSG_TRUNC gives the real length of the datagram, not the part that fit the buffer. A reply longer than a
      // peer's `expected` is then dropped by the size check instead of being accepted as its truncated prefix.
      const ssize_t received = ::recvfrom(m_socket.fd(), m_receive_buffer.data(), m_receive_buffer.size(), MSG_TRUNC,
                                          reinterpret_cast<sockaddr *>(&source), &source_length);

      // A receive that returned nothing: the timeout (the retransmit tick's pace), or a signal that interrupted the
      // wait, which a loaded host under a sanitizer produces as EINTR. The round waits on in both cases, as the leave
      // grace does.
      const bool timed_out = received == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
      if (received == -1 && !timed_out) {
        throw EnvironmentError(ErrorCode::SOCKET_IO, "Failed to receive data: " + std::string(std::strerror(errno)));
      }

      if (deadline_expired()) {
        break;  // every peer heard: the deadline ends the wait for the confirmations; the warning names them
      }
      if (std::chrono::steady_clock::now() >= m_next_retransmit) {
        retransmit_tick();
      }
      if (!timed_out) {
        handle_datagram(received, source);
      }
    }

    leave_grace();
    warn_unconfirmed();
  }

 private:
  /** Whether every peer's payload has been accepted. */
  [[nodiscard]] bool heard_all() const { return m_heard.size() == m_peers.size(); }

  [[nodiscard]] bool done() const {
    return heard_all() && (m_confirmed.size() == m_peers.size() || m_linger_ticks >= constants::BOOTSTRAP_LINGER_TICKS);
  }

  /** The names of the peers at `indexes`, as a lazy view: a log level that discards the line costs no allocation. */
  [[nodiscard]] auto names_of(const std::vector<std::size_t> &indexes) const {
    return indexes | std::views::transform([this](std::size_t i) -> const std::string & { return m_peers[i].name; });
  }

  /**
   * Sends the staged buffer to `address`: the header and `payload_size` bytes, not the buffer's capacity. The buffer
   * is sized for the largest payload across the peers, and the rest would be stale bytes. Whether a failure is fatal
   * is the caller's decision. The initial sends and the replies throw; the retransmit tick, the early re-ask and the
   * leave grace carry on.
   * \return false if sendto failed, errno set
   */
  bool send_to(const sockaddr_in &address, std::size_t payload_size) {
    return ::sendto(m_socket.fd(), m_send_buffer.data(), net::OOB_HEADER_SIZE + payload_size, 0,
                    reinterpret_cast<const sockaddr *>(&address), sizeof(address))
        != -1;
  }

  /** Stages the payload of the peer at `peer_index` behind a header with `flag` and sends it to `address`. \see
   * send_to */
  bool send_payload_to(std::size_t peer_index, std::uint8_t flag, const sockaddr_in &address) {
    m_send_buffer[offsetof(net::OobHeader, flag)] = flag;
    std::ranges::copy(m_peers[peer_index].outgoing, m_send_buffer.begin() + net::OOB_HEADER_SIZE);
    return send_to(address, m_peers[peer_index].outgoing.size());
  }

  /**
   * Sends the initial datagram to every peer. These sends throw: nothing has been established yet, and a failure here
   * is a misconfiguration, not congestion.
   * \throws `EnvironmentError` (`socket-io`) when a send of the initial fails ("Failed to send data").
   */
  void send_initials() {
    for (std::size_t i = 0; i < m_peers.size(); ++i) {
      if (!send_payload_to(i, net::OOB_FLAG_INITIAL, socket_address(m_peers[i].endpoint))) {
        throw EnvironmentError(ErrorCode::SOCKET_IO, "Failed to send data");
      }
    }
  }

  /**
   * Whether the round's deadline has passed. Checked before the tick, so an expired round does not spend one last
   * re-send on peers it is about to give up on. Checked only on a wakeup, which is why expiry can be up to one
   * BOOTSTRAP_RETRANSMIT late (the option's doc says so).
   * \return true when the deadline passed and every peer was heard: it ends the wait for the confirmations
   * \throws `EnvironmentError` (`peer-unreachable`) when the deadline passed and peers are still missing; the
   *         message names them.
   */
  [[nodiscard]] bool deadline_expired() const {
    if (!m_deadline.has_value() || std::chrono::steady_clock::now() < *m_deadline) {
      return false;
    }
    if (heard_all()) {
      return true;
    }

    std::vector<system::Peer> missing;
    for (const std::size_t peer_index : system::unanswered_positions(m_peer_keys, m_heard)) {
      missing.push_back(
          system::Peer{.name = m_peers[peer_index].name, .endpoint = m_peers[peer_index].endpoint, .is_self = false});
    }
    assert(m_round.timeout.has_value() && "the deadline exists only when the round has a timeout");
    throw EnvironmentError(ErrorCode::PEER_UNREACHABLE, system::bootstrap_timeout_message(*m_round.timeout, missing));
  }

  /**
   * Re-sends the initial to every peer not yet settled: the retransmit tick. Those are the peers still missing, from
   * whom nothing was accepted (a corrected record still lands on a re-sent hello's reply). And the peers heard whose
   * confirmation never came: their copy of the hello was lost, or the reply.
   *
   * Nothing acknowledges the initial, so the loop must be able to ask again. A single lost datagram would otherwise
   * block this process forever, and with it every peer waiting on its answer. Losing one is ordinary: a receive
   * queue that overflows when every process sends at once, or an arrival before the peer bound its socket. On RDMA
   * both bootstrap phases share this port, and a peer still in the other phase drops the datagram on the phase check.
   * The tick is driven by the clock, not by the receive timeout. On a busy cluster this socket is never idle, since
   * every peer's own retransmissions keep waking it. A loop that only re-sent on EAGAIN would be the one process
   * that never asks again, and precisely the one everyone else is waiting on.
   *
   * A tick never throws. It fires in exactly the regime it exists to survive: every process in the cluster
   * re-sending at once. There a transient ENOBUFS (or a momentary EPERM or ENETUNREACH while a link settles) is a
   * symptom of the burst, not a broken cluster. Aborting the round on one would make the failure more likely the
   * longer a run waits. The next tick re-sends anyway, so a dropped send costs one tick; the loop's own exit
   * condition, not this send, decides when it is done. A streak of BOOTSTRAP_SEND_FAILURE_TICKS ticks in which
   * nothing went out is logged once at ERROR: past that point the silence is a link or a rule, not congestion.
   */
  void retransmit_tick() {
    // Pending: every peer not both heard and confirmed. Missing: the ones not heard at all.
    std::set<std::uint64_t> settled;
    std::ranges::set_intersection(m_heard, m_confirmed, std::inserter(settled, settled.end()));
    const std::vector<std::size_t> pending = system::unanswered_positions(m_peer_keys, settled);
    const std::vector<std::size_t> missing = system::unanswered_positions(m_peer_keys, m_heard);
    if (heard_all()) {
      ++m_linger_ticks;
    }

    std::size_t failed = 0;
    int send_errno = 0;
    for (const std::size_t peer_index : pending) {
      if (!send_payload_to(peer_index, net::OOB_FLAG_INITIAL, socket_address(m_peers[peer_index].endpoint))) {
        send_errno = errno;  // read right after the failing sendto, before another call overwrites it
        ++failed;
      }
    }

    // A tick that got nothing out at all continues the streak; one send that lands ends it.
    m_failed_ticks = (!pending.empty() && failed == pending.size()) ? m_failed_ticks + 1 : 0;
    if (m_failed_ticks == constants::BOOTSTRAP_SEND_FAILURE_TICKS) {
      // Exactly once per streak (equality, not >=), at a level the release default shows.
      Logger::get().error(
          "{}: every retransmit has failed for {} consecutive ticks ({} ms); still missing {} peer(s): {}. Last send error: {}",
          m_round.label, m_failed_ticks,
          constants::BOOTSTRAP_SEND_FAILURE_TICKS * constants::BOOTSTRAP_RETRANSMIT.count(), pending.size(),
          fmt::join(names_of(pending), ", "), std::system_category().message(send_errno));
    }

    // One line per tick naming who is still missing, at debug, so a stalled round is diagnosable without tcpdump.
    // The names go through a lazy view, so a level that discards the line costs no allocation.
    std::vector<std::size_t> heard_unconfirmed;
    std::ranges::copy_if(pending, std::back_inserter(heard_unconfirmed),
                         [&](std::size_t peer_index) { return m_heard.contains(m_peer_keys[peer_index]); });
    Logger::get().debug("{}: re-sent to {} peer(s): {} still missing ({}), {} heard but not yet confirming ({}){}",
                        m_round.label, pending.size(), missing.size(), fmt::join(names_of(missing), ", "),
                        heard_unconfirmed.size(), fmt::join(names_of(heard_unconfirmed), ", "),
                        failed != 0 ? fmt::format(" ({} send(s) failed, retrying next tick)", failed) : "");

    m_next_retransmit = std::chrono::steady_clock::now() + constants::BOOTSTRAP_RETRANSMIT;
  }

  /**
   * Answers a late DISCOVERY hello with the local record. The hello comes from a peer that has not finished the
   * phase this round's caller left. Answering it is the other half of the retransmit. This process can no longer be
   * reached by the discovery loop it exited, so everyone who moved on drops that peer's hellos. The peer would
   * re-send them forever into silence, while everyone here waits on the answer it never gets around to sending, and
   * the bootstrap would never complete. The reply is exactly the datagram the discovery loop would have sent (same
   * phase, same record, `OOB_FLAG_REPLY`), so the straggler's own checks accept it unchanged. Only a known
   * (ip, port) is answered: a process in this loop must not become a record reflector for foreign traffic. Best
   * effort, like the tick: the peer is retransmitting anyway.
   * \return whether the datagram was a late hello (answered or not)
   */
  bool answer_if_late_hello(ssize_t received, const sockaddr_in &source) {
    if (!m_round.late_hello_reply.has_value() || m_round.phase != net::OobPhase::EXCHANGE) {
      return false;
    }

    // MSG_TRUNC reported the real length; only what fit the buffer is there to read.
    const auto in_buffer =
        static_cast<std::size_t>(std::min<ssize_t>(received, static_cast<ssize_t>(m_receive_buffer.size())));
    if (!is_late_hello(std::span<const std::uint8_t>(m_receive_buffer.data(), in_buffer))) {
      return false;
    }

    if (m_index_of.contains(key_of(source)) && !answer_late_hello(m_socket.fd(), source, *m_round.late_hello_reply)) {
      Logger::get().debug("{}: could not answer a late discovery hello from {}:{}; it will ask again", m_round.label,
                          net::IpAddress::from_network_u32(source.sin_addr.s_addr).to_string(), ntohs(source.sin_port));
    }
    return true;
  }

  /**
   * Handles one datagram of the round, `received` bytes from `source`. A late hello is answered. Anything short,
   * foreign, of another phase or flag, from an unknown (ip, port) or of another size than the peer's `expected` is
   * dropped. Every initial (`OOB_FLAG_INITIAL`) is answered, and so is the first datagram of a peer not yet replied
   * to, a reply (`OOB_FLAG_REPLY`) included. A reply is recorded as the peer's confirmation. The payload is offered
   * to `accept` once per peer. When the last peer is heard and some have not confirmed, those are asked again at
   * once.
   * \throws `EnvironmentError` (`socket-io`) when a reply cannot be sent: nothing is established yet.
   */
  void handle_datagram(ssize_t received, const sockaddr_in &source) {
    if (std::cmp_less(received, net::OOB_HEADER_SIZE)) {
      return;  // too short to carry a header
    }
    if (answer_if_late_hello(received, source)) {
      return;
    }

    net::OobHeader header{};
    std::memcpy(&header, m_receive_buffer.data(), net::OOB_HEADER_SIZE);
    // The magic, the version and the phase must all match. Anything else is foreign traffic on this port: a stray
    // from the other phase, another binary, random noise. A flag above `OOB_FLAG_REPLY` is malformed.
    if (!net::oob_header_accept(header, m_round.phase) || header.flag > net::OOB_FLAG_REPLY) {
      return;
    }

    // The sender is the (source ip, source port) pair. On a host running several commpass processes the IP names
    // the machine, and only the port names the process. A well-framed datagram from a pair this round does not
    // know is foreign noise.
    const auto sender = m_index_of.find(key_of(source));
    if (sender == m_index_of.end()) {
      return;
    }
    const std::size_t peer_index = sender->second;
    const std::uint64_t key = m_peer_keys[peer_index];

    // The datagram must carry exactly the payload expected from this peer. A header-only or short datagram from a
    // known pair would otherwise be fed to the caller and partially populate whatever it builds from it.
    if (std::cmp_not_equal(received, net::OOB_HEADER_SIZE + m_peers[peer_index].expected)) {
      return;
    }

    // Every `OOB_FLAG_INITIAL` is answered, so the peer's own loop can complete. So is the first datagram from a
    // peer this node has not replied to yet, an `OOB_FLAG_REPLY` included. A reply is what confirms a peer. So a
    // peer that first hears this node through a reply (its copy of the hello was lost, or arrived before it bound)
    // is answered once as well. Without that answer the two would hold each other's payload while this node waited
    // a linger for a confirmation nobody had a reason to send.
    if (header.flag == net::OOB_FLAG_INITIAL || !m_replied.contains(key)) {
      if (!send_payload_to(peer_index, net::OOB_FLAG_REPLY, source)) {
        throw EnvironmentError(ErrorCode::SOCKET_IO, "Failed to send data");
      }
      m_replied.insert(key);
    }

    // An `OOB_FLAG_REPLY` answers a datagram of ours: the peer holds our payload.
    if (header.flag == net::OOB_FLAG_REPLY) {
      m_confirmed.insert(key);
    }

    // Each peer sends us up to two datagrams (its initial and its reply to ours), plus a copy of either per
    // retransmit tick that crossed on the wire. The caller sees one accepted payload per peer. A payload the caller
    // rejects leaves the peer pending: its next datagram is offered again, so a corrected record still lands.
    if (m_heard.contains(key)) {
      return;
    }
    if (!m_accept(
            peer_index,
            m_receive_buffer.slice(net::OOB_HEADER_SIZE, static_cast<std::size_t>(received) - net::OOB_HEADER_SIZE))) {
      return;
    }
    m_heard.insert(key);

    if (heard_all() && m_confirmed.size() < m_peers.size()) {
      ask_unconfirmed_now();
    }
  }

  /**
   * Re-sends the initial at once to the peers that have not confirmed, without waiting for the next tick. The round
   * calls it when the last peer is heard and some have not confirmed. A present peer answers within a round trip and
   * the round leaves at once; only a gone peer costs the linger. Best effort, like the tick: the tick asks again.
   */
  void ask_unconfirmed_now() {
    for (const std::size_t peer_index : system::unanswered_positions(m_peer_keys, m_confirmed)) {
      (void) send_payload_to(peer_index, net::OOB_FLAG_INITIAL, socket_address(m_peers[peer_index].endpoint));
    }
    m_next_retransmit = std::chrono::steady_clock::now() + constants::BOOTSTRAP_RETRANSMIT;
  }

  /**
   * Answers, for a short grace after the round is done, the hellos of known peers that still arrive; anything else
   * is dropped. The datagram that completed this round may have a hello right behind it. A peer that lost our reply
   * re-asks back-to-back with the reply that confirmed us, and a round that left on the spot could not answer it.
   * The peer, not stranded, would then linger its ticks and warn for nothing.
   */
  void leave_grace() {
    m_socket.set_receive_timeout(constants::BOOTSTRAP_LEAVE_GRACE);
    const auto grace_until = std::chrono::steady_clock::now() + constants::BOOTSTRAP_LEAVE_GRACE;

    while (std::chrono::steady_clock::now() < grace_until) {
      sockaddr_in source{};
      socklen_t source_length = sizeof(source);
      const ssize_t received = ::recvfrom(m_socket.fd(), m_receive_buffer.data(), m_receive_buffer.size(), MSG_TRUNC,
                                          reinterpret_cast<sockaddr *>(&source), &source_length);
      // A timeout or a signal waits on; any other receive error ends the grace. A short datagram is dropped.
      if (std::cmp_less(received, net::OOB_HEADER_SIZE)) {
        if (received == -1 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          break;
        }
        continue;
      }

      // Only an initial of this phase, from a known peer and of that peer's size, is answered.
      net::OobHeader header{};
      std::memcpy(&header, m_receive_buffer.data(), net::OOB_HEADER_SIZE);
      if (!net::oob_header_accept(header, m_round.phase) || header.flag != net::OOB_FLAG_INITIAL) {
        continue;
      }
      const auto sender = m_index_of.find(key_of(source));
      if (sender == m_index_of.end()
          || std::cmp_not_equal(received, net::OOB_HEADER_SIZE + m_peers[sender->second].expected)) {
        continue;
      }

      // Best effort: the peer re-asks at its next tick.
      (void) send_payload_to(sender->second, net::OOB_FLAG_REPLY, source);
    }
  }

  /**
   * Logs a warning that names the peers heard but never confirming, if any, at a level the release default shows. A
   * peer may be stranded in its own round, waiting on a reply this node can no longer give. Or it left confirmed
   * while our re-sent hello was in flight (one lost reply).
   */
  void warn_unconfirmed() const {
    if (m_confirmed.size() >= m_peers.size()) {
      return;
    }
    const std::vector<std::size_t> unconfirmed = system::unanswered_positions(m_peer_keys, m_confirmed);
    Logger::get().warning(
        "{}: left with {} peer(s) heard but never confirming they received this node's payload, after asking {} more time(s): {} (a peer still waiting on this node may be stranded; one that left confirmed is not)",
        m_round.label, unconfirmed.size(), m_linger_ticks + 1, fmt::join(names_of(unconfirmed), ", "));
  }
};
}  // namespace

bool is_late_hello(std::span<const std::uint8_t> datagram) noexcept {
  if (datagram.size() != net::OOB_HEADER_SIZE + system::DiscoveryRecord::SIZE) {
    return false;
  }
  net::OobHeader header{};
  std::memcpy(&header, datagram.data(), net::OOB_HEADER_SIZE);
  return net::oob_header_accept(header, net::OobPhase::DISCOVERY) && header.flag == net::OOB_FLAG_INITIAL;
}

bool answer_late_hello(int fd, const sockaddr_in &source, std::span<const std::uint8_t> record) noexcept {
  std::array<std::uint8_t, net::OOB_HEADER_SIZE + system::DiscoveryRecord::SIZE> reply{};
  const net::OobHeader header{
      .magic = net::OOB_MAGIC,
      .version = net::OOB_VERSION,
      .phase = static_cast<std::uint8_t>(net::OobPhase::DISCOVERY),
      .flag = net::OOB_FLAG_REPLY,  // a reply: the straggler must not answer it again
  };
  std::memcpy(reply.data(), &header, net::OOB_HEADER_SIZE);
  const std::size_t copied = std::min(record.size(), reply.size() - net::OOB_HEADER_SIZE);
  std::copy_n(record.begin(), static_cast<std::ptrdiff_t>(copied), reply.begin() + net::OOB_HEADER_SIZE);
  return ::sendto(fd, reply.data(), net::OOB_HEADER_SIZE + copied, 0, reinterpret_cast<const sockaddr *>(&source),
                  sizeof(source))
      != -1;
}

void run_round(const Round &round, std::span<const RoundPeer> peers, const Accept &accept) {
  RoundRun(round, peers, accept).run();
}

}  // namespace commpass::discovery
