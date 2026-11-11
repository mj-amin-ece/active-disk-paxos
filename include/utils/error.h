#pragma once

#include <stdexcept>
#include <string>
#include <string_view>

/*
 * The error model of the library (layer 1, utils): one code per kind of cause and three exception classes for the three
 * groups. A code has a name, which a test matches on. Every throw of every layer above uses one of these; the exception
 * map is generated from the codes' comments here (`analysis/exceptions/census.py`).
 */

namespace commpass {

/**
 * Every throw of the library carries one of these. There is one code per kind of cause, not per site, and the three
 * groups are the three classes below. A test matches on the code, never on the message. Each code's comment reads
 * `<when>. Do: <what to do>.`. The exception map (`docs/internal/internals/exceptions.md`) is generated from these
 * comments and the census of the throw sites (`analysis/exceptions/census.py`); a new code is documented here and
 * nowhere else.
 */
enum class ErrorCode {
  // configuration: the caller asked for something this host or this cluster cannot do (ConfigError)
  UDP_MULTICAST_GROUP,  ///< `Options::udp_multicast_group` is not a multicast address, or the interface refused to join
                        ///< it. Do: pick an address in 224.0.0.0/4 (239.255.0.0/16 for a site) and check the
                        ///< interface's MULTICAST flag.
  UNKNOWN_BACKEND,      ///< no backend is registered for the kind Options named. Do: name a kind of `backends::Kind`.
  BACKEND_UNAVAILABLE,  ///< the backend asked for is not usable by every node, or no backend is. Do: let the registry
                        ///< choose, or fix the node that lacks it.
  ONE_PROCESS_PER_HOST,  ///< the peer list puts two processes on one host, and the backend asked for serves one process
                         ///< per host (a registered backend may declare it; no built-in one does). Do: one process per
                         ///< host on that backend.
  PEER_LIST_WITHOUT_SELF,  ///< no peer-list entry names this process. Do: list this node's address.
  PEER_LIST_MISMATCH,  ///< a peer's record numbers itself at another position than this node's list gives it. Do: give
                       ///< every node the same list.
  PEER_RECORD,     ///< a peer's discovery record this binary cannot read: another OOB_VERSION or a malformed capability
                   ///< blob. Do: deploy one tree on every node.
  INVALID_OPTION,  ///< an Options field outside its domain (port 0, a policy outside the enum, a UMEM frame count that
                   ///< is not a power of two). Do: the field's doc gives the domain.
  INVALID_ADDRESS,    ///< an address string that is not an IPv4 address, an Ethernet address, an RDMA address or a
                      ///< `name=ip[:port]` entry, or a duplicate entry. Do: fix the string.
  SLOT_EXCEEDS_MTU,   ///< `Options::arena.slot_bytes` is above the interface's MTU on UDP or AF_XDP, where a frame
                      ///< cannot
                      ///< exceed it. Do: a slot at or under the MTU, or RDMA, whose unicast segments at the path MTU.
  PAYLOAD_TOO_LARGE,  ///< a payload above what the backend carries in one packet: the slot, the UMEM frame, the UD MTU.
                      ///< Do: a smaller payload type.
  PAYLOAD_TAG_COLLISION,   ///< two payload types whose names hash to one frame tag on one instance. Do: specialise
                           ///< meta::payload_tag for one.
  REGISTER_TAG_COLLISION,  ///< two register names whose hashes collide on one instance. Do: rename one.
  REGISTER_MISMATCH,  ///< a replica holds a register of another size or plane under the id a batch named. Do: create
                      ///< the
                      ///< register identically on every node.
  REGISTER_CONFIG,    ///< a register this cluster cannot host: more than 64 members, no replica, a value size outside
                      ///< 1..1024, a duplicate name, a one-sided register the plane cannot serve. Also a retransmission
                      ///< option out of its range. Do: the message names the rule.
  PLANE_UNSUPPORTED,  ///< the operation needs a plane this backend (or this instance: a single node has no backend)
                      ///< does
  ///< not have: one-sided atomics, passive writes, kernel-side routines, hardware multicast. Do: ask
  ///< `one_sided_supported()` / `is_kernel_action_supported()` first.
  KERNEL_ROUTINE_SHAPE,  ///< a kernel-side routine whose update reads packet fields it cannot have (timeout_kernel's
                         ///< expiry). Do: an update over the state alone.
  COMPILER_MISSING,      ///< a kernel-side routine whose program is not in the store, or is not an ELF there, on a node
                         ///< without clang. Do: install clang, or use the routine's user-space twin. The source the
                         ///< refusal names is kept under the store's `missing/` with this node's port, position and
                         ///< peers: compile it elsewhere and place the object.
  CONFIG_AFTER_RUN,  ///< `config_options` after `run()`: the configuration is applied in run()'s prologue. Do: call it
                     ///< between init and run.
  QUEUES,  ///< a queue the NIC lacks, two queues with flow steering (one flow goes to one queue), or a proper subset
           ///< without it (a subset misses flows). The queue set is fixed at init, so a list that differs from init's
           ///< is refused too. Do: one entry, set at init.
  ISOLATION_IN_USE,  ///< a second instance of this process asked for isolation while another holds the cgroup: one
                     ///< cgroup
                     ///< per process is the kernel's model. Do: one instance per process asks for isolation; the others
                     ///< run with IsolationLevel::NONE.
  CAPACITY,   ///< a pool the caller configured is exhausted: the UMEM frames, the arena's slots, the dispatcher's
              ///< program slots, the redirect sockets. Do: fewer in flight, or a larger pool where an Option
              ///< sizes it.
  DSL_FIELD,  ///< a kernel-side expression names a field of another type, or past the payload or the state. Do: name
              ///< members of the payload type, or of the one State the routine reads.

  // environment: the operating system or a device refused something the library needs (EnvironmentError)
  CGROUP_WRITE,   ///< a cgroup could not be created, read or written, or a cpuset write did not take effect. Do: run as
                  ///< root with cgroup v2 mounted, or isolation NONE.
  TOO_FEW_CORES,  ///< `HIGH_PERFORMANCE` on a host with fewer than four cores: every sibling cgroup of the root is
                  ///< moved
                  ///< off the instance's cores and three must remain. Do: `BALANCED`, or a larger host.
  INTERRUPT,  ///< a NIC interrupt's affinity could not be read or written (`/proc/irq/<n>/smp_affinity_list`: no root,
              ///< a vector the kernel manages). Do: run as root, or leave `queues` empty.
  ISOLATION,  ///< the host cannot give the cores asked for: not enough cores, no boot-isolated cores for REQUIRE, an
              ///< affinity call refused. Do: isolation NONE or BALANCED, or boot with isolcpus.
  XDP_COMPILE,  ///< clang rejected a generated program or could not be run. Do: install clang; the message quotes the
                ///< program.
  XDP_ATTACH,  ///< the kernel refused the XDP link, or the process lacks the privilege. Do: run as root on an interface
               ///< with XDP support.
  XDP_SETUP,   ///< a BPF object, map or UMEM could not be created, loaded or pinned, or the interface has no XDP. Do:
               ///< the
               ///< kernel log usually says why; check libbpf's version.
  INTERFACE_QUERY,  ///< an ioctl or ethtool query on the interface was refused (its MTU, features, strings, ntuple).
                    ///< Do:
                    ///< run as root; check the driver supports the query.
  NO_INTERFACE,  ///< no usable network interface, or none with the name, index or address given. Do: name an interface
                 ///< that is up and has an IPv4 address.
  NO_RDMA_PORT,  ///< the interface has no RDMA port behind it. Do: an RDMA-capable interface, or another backend.
  HOST_QUERY,    ///< the kernel version or another host fact could not be read. Do: an unusual host; the message names
                 ///< the
                 ///< call.
  SOCKET_SETUP,  ///< a socket could not be created, duplicated, bound, bound to the device or given an option. Do: the
                 ///< port may be taken (another process on this host?), the device may not exist.
  SOCKET_IO,  ///< a send or receive syscall failed in a way the loop cannot recover from (EBADF, ENOTSOCK, EFAULT), or
              ///< discovery's datagrams could not be sent or received. Do: the socket was closed under the library;
              ///< restart the instance.
  VERBS_SETUP,  ///< a verbs object could not be created or moved to its state: device, protection domain, region,
                ///< channel, queue, pair, address handle, multicast group. Do: check the device (`ibv_devinfo`), its
                ///< link, and that the port is up.
  VERBS_POST,   ///< a work request the device refused to post (a receive, a passive write, a one-sided operation). Do:
                ///< the queue is full or the pair is dead; a send is dropped and counted instead.
  VERBS_POLL,   ///< ibv_poll_cq, ibv_req_notify_cq or ibv_get_cq_event failed: the device is gone. Do: restart the
                ///< instance.
  LOOP_DESCRIPTOR,    ///< the loop's eventfd could not be created or its ppoll failed. Do: an unusual host; the message
                      ///< names the call.
  ALLOCATION,         ///< memory for a pool could not be allocated or aligned. Do: a smaller pool.
  ATOMIC_BYTE_ORDER,  ///< the RDMA device answered the atomic byte-order probe in neither order. Do: this device cannot
                      ///< serve one-sided atomics; the message plane works.
  PEER_UNREACHABLE,   ///< a blocking operation needed a peer that is marked unreachable or whose completion failed: a
                      ///< one-sided verb, a passive read, a register batch past its quorum. Do: the peer is down
                      ///< (crash-stop); a protocol reads `cluster().remote(p).reachable()`.

  // logic: a method was called where the programming model forbids it (LogicError)
  OFF_LOOP_THREAD,  ///< step(), run(), cron() or timeout() from a thread other than the loop's. Do: those calls belong
                    ///< to
                    ///< the thread that runs or steps the loop.
  REENTRANT_STEP,   ///< step() from inside a callback of the same loop (a routine, a timer, a posted task), a blocking
                    ///< register await included. Do: use await_async there.
  STALE_TIMER_HANDLE,    ///< a default-constructed TimerHandle, which names no timer. Do: keep the handle cron() or
                         ///< timeout() returned.
  STALE_QUORUM_HANDLE,   ///< a default-constructed QuorumHandle, which names no kernel-side quorum, or one whose quorum
                         ///< was removed. Do: keep the handle quorum_kernel() returned; remove once.
  STALE_OFFLOAD_HANDLE,  ///< a kernel-side routine's handle that names no installed routine: default-constructed, or
                         ///< the routine was removed. Do: keep the handle the registration returned; remove once.
  FRAME_TAKEN_TWICE,     ///< Frame::take on a frame already taken. Do: take once, keep the Held.
  FRAME_NOT_TAKABLE,  ///< Frame::take on a frame nobody owns (built from a packet alone), or of a tag an ack re-sends
                      ///< (the re-send owns the frame). Do: a receive on a tag without an ack, or a copy.
  HELD_FRAME_SENT,  ///< a frame a routine holds (net::Held) handed to send. A held frame is read, not re-sent: its slot
  ///< would go to the TX ring or a re-send request while the holder reads it. Do: copy its payload into
  ///< a packet of create_packet.
  NESTED_WAIT,  ///< a blocking one-sided verb or passive read from inside the completion handler, which runs inside
                ///< another verb's wait. Do: post from a handler, do not block.
  UNKNOWN_POSITION,  ///< a position that is self, outside the cluster, not discovered, or not a peer of this channel.
                     ///< Do: positions come from cluster().position(name) and the frames' sender().
  FOREIGN_BUFFER,    ///< a packet that did not come from this backend's create_packet, or a receive buffer where a send
                     ///< buffer is required. Do: create the packet with the backend that sends it.
  SLOT_STATE,  ///< a slot acquired twice or released twice (the arena, the dispatcher's program slots). Do: a library
               ///< invariant; report it.
  LANDING_RING_EXHAUSTED,  ///< the target already holds ATOMIC_SLOTS_PER_TARGET unreaped one-sided operations. Do: reap
                           ///< before posting more to that target.
  BATCH_STATE,   ///< a register batch used against its state: a stale or moved-from handle, a closed batch, two
                 ///< operations for one rank, a rank out of range. Also an await twice, more successes than
                 ///< operations, or 65 batches in flight. Do: the Registers page's batch section.
  REGISTER_USE,  ///< self() on a CLIENT node; a Register<T> handle whose T is not the register's size or whose id names
                 ///< no register; a second batch while one is open. Do: wid() is every node's identity;
  ///< create_register<T> sizes the handle; await or end the open batch, or pipeline on a second register.
  OUT_OF_RANGE,  ///< an index outside its range: a buffer slice, a serialised field, a landing-ring target, an atomic
                 ///< word outside the plane. Do: a library invariant or a bad argument; the message names the range.
  BAD_ARGUMENT,  ///< an argument the API does not allow: split(0), payload counts that match no positions, a second
                 ///< create_state, a second choose_backend after a register exists. Do: the method's doc.
  REMOTE_INTERFACE,  ///< a query or a setting that only this node's own interface supports was made on a peer's. Do:
                     ///< ask
                     ///< the peer.
  INTERNAL,  ///< a library invariant failed: a completion of the wrong type on a queue, an unknown feature kind, a
             ///< registry entry registered twice, positions assigned twice. Do: report it with the message.
};

/** The stable, kebab-case name of a code: what a log line prints and a test may compare. */
[[nodiscard]] constexpr std::string_view to_string(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::UDP_MULTICAST_GROUP: return "udp-multicast-group";
    case ErrorCode::UNKNOWN_BACKEND: return "unknown-backend";
    case ErrorCode::BACKEND_UNAVAILABLE: return "backend-unavailable";
    case ErrorCode::ONE_PROCESS_PER_HOST: return "one-process-per-host";
    case ErrorCode::PEER_LIST_WITHOUT_SELF: return "peer-list-without-self";
    case ErrorCode::PEER_LIST_MISMATCH: return "peer-list-mismatch";
    case ErrorCode::PEER_RECORD: return "peer-record";
    case ErrorCode::INVALID_OPTION: return "invalid-option";
    case ErrorCode::DSL_FIELD: return "dsl-field";
    case ErrorCode::INVALID_ADDRESS: return "invalid-address";
    case ErrorCode::SLOT_EXCEEDS_MTU: return "slot-exceeds-mtu";
    case ErrorCode::PAYLOAD_TOO_LARGE: return "payload-too-large";
    case ErrorCode::PAYLOAD_TAG_COLLISION: return "payload-tag-collision";
    case ErrorCode::REGISTER_TAG_COLLISION: return "register-tag-collision";
    case ErrorCode::REGISTER_MISMATCH: return "register-mismatch";
    case ErrorCode::REGISTER_CONFIG: return "register-config";
    case ErrorCode::PLANE_UNSUPPORTED: return "plane-unsupported";
    case ErrorCode::KERNEL_ROUTINE_SHAPE: return "kernel-routine-shape";
    case ErrorCode::COMPILER_MISSING: return "compiler-missing";
    case ErrorCode::CONFIG_AFTER_RUN: return "config-after-run";
    case ErrorCode::QUEUES: return "queues";
    case ErrorCode::ISOLATION_IN_USE: return "isolation-in-use";
    case ErrorCode::CAPACITY: return "capacity";
    case ErrorCode::CGROUP_WRITE: return "cgroup-write";
    case ErrorCode::TOO_FEW_CORES: return "too-few-cores";
    case ErrorCode::INTERRUPT: return "interrupt";
    case ErrorCode::ISOLATION: return "isolation";
    case ErrorCode::XDP_COMPILE: return "xdp-compile";
    case ErrorCode::XDP_ATTACH: return "xdp-attach";
    case ErrorCode::XDP_SETUP: return "xdp-setup";
    case ErrorCode::INTERFACE_QUERY: return "interface-query";
    case ErrorCode::NO_INTERFACE: return "no-interface";
    case ErrorCode::NO_RDMA_PORT: return "no-rdma-port";
    case ErrorCode::HOST_QUERY: return "host-query";
    case ErrorCode::SOCKET_SETUP: return "socket-setup";
    case ErrorCode::SOCKET_IO: return "socket-io";
    case ErrorCode::VERBS_SETUP: return "verbs-setup";
    case ErrorCode::VERBS_POST: return "verbs-post";
    case ErrorCode::VERBS_POLL: return "verbs-poll";
    case ErrorCode::LOOP_DESCRIPTOR: return "loop-descriptor";
    case ErrorCode::ALLOCATION: return "allocation";
    case ErrorCode::ATOMIC_BYTE_ORDER: return "atomic-byte-order";
    case ErrorCode::PEER_UNREACHABLE: return "peer-unreachable";
    case ErrorCode::OFF_LOOP_THREAD: return "off-loop-thread";
    case ErrorCode::REENTRANT_STEP: return "reentrant-step";
    case ErrorCode::STALE_TIMER_HANDLE: return "stale-timer-handle";
    case ErrorCode::STALE_QUORUM_HANDLE: return "stale-quorum-handle";
    case ErrorCode::STALE_OFFLOAD_HANDLE: return "stale-offload-handle";
    case ErrorCode::FRAME_TAKEN_TWICE: return "taken-twice";
    case ErrorCode::FRAME_NOT_TAKABLE: return "frame-not-takable";
    case ErrorCode::HELD_FRAME_SENT: return "held-frame-sent";
    case ErrorCode::NESTED_WAIT: return "nested-wait";
    case ErrorCode::UNKNOWN_POSITION: return "unknown-position";
    case ErrorCode::FOREIGN_BUFFER: return "foreign-buffer";
    case ErrorCode::SLOT_STATE: return "slot-state";
    case ErrorCode::LANDING_RING_EXHAUSTED: return "landing-ring-exhausted";
    case ErrorCode::BATCH_STATE: return "batch-state";
    case ErrorCode::REGISTER_USE: return "register-use";
    case ErrorCode::OUT_OF_RANGE: return "out-of-range";
    case ErrorCode::BAD_ARGUMENT: return "bad-argument";
    case ErrorCode::REMOTE_INTERFACE: return "remote-interface";
    case ErrorCode::INTERNAL: return "internal";
  }
  return "unknown";
}

/**
 * The base of every exception the library throws: a code a caller can match and a sentence for a human. It is a
 * `std::runtime_error`, so a catch site written for that type catches it too.
 */
class Error : public std::runtime_error {
 private:
  ErrorCode m_code;

 public:
  /** An error with its code and its sentence for a human; the three classes below forward to it. */
  Error(ErrorCode code, const std::string &message) : std::runtime_error(message), m_code(code) {}

  [[nodiscard]] ErrorCode code() const noexcept { return m_code; }
};

/** The caller's configuration cannot be honoured on this host or in this cluster. */
class ConfigError : public Error {
 public:
  using Error::Error;
};

/** The operating system or a device refused something the library needs. */
class EnvironmentError : public Error {
 public:
  using Error::Error;
};

/** A method was called where the programming model forbids it, or a library invariant failed. */
class LogicError : public Error {
 public:
  using Error::Error;
};

}  // namespace commpass
