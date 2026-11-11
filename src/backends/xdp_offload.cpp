#include "backends/xdp_offload.h"

#include "backends/registry.h"
#include "utils/error.h"
#include "utils/logger.h"
#include "xdp/attach_mode.h"
#include "xdp/programs/subprogs/quorum.h"
#include "xdp/programs/subprogs/receive.h"
#include "xdp/programs/subprogs/timeout.h"

#include <fmt/format.h>

/*
 * The installs and removals of the XDP offload (layer 7, backends): each kind of routine to its sub-program, a
 * TIMEOUT's arming rule, the handle's generation check.
 */

namespace commpass::backends {

xdp::Dispatcher &XdpOffload::dispatcher() {
  if (m_attached == nullptr) {
    m_attached = &m_dispatcher();
  }
  return *m_attached;
}

bool XdpOffload::accepts(const RoutineSpec & /*spec*/) const noexcept {
  return true;
}

namespace {
/** A routine kind's name in a message. */
const char *kind_name(RoutineSpec::Kind kind) noexcept {
  switch (kind) {
    case RoutineSpec::Kind::RECEIVE: return "Receive";
    case RoutineSpec::Kind::QUORUM: return "Quorum";
    case RoutineSpec::Kind::TIMEOUT: return "Timeout";
  }
  return "unknown";
}
}  // namespace

OffloadHandle XdpOffload::install(const RoutineSpec &spec) {
  if (!accepts(spec)) [[unlikely]] {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED,
                      fmt::format("the XDP offload cannot take a {} routine", kind_name(spec.kind)));
  }

  // The routine's sub-program, generated, compiled and attached into a slot of the dispatcher.
  xdp::Dispatcher &target = dispatcher();
  std::size_t slot = 0;
  switch (spec.kind) {
    case RoutineSpec::Kind::RECEIVE:
      slot = target.emplace_program<xdp::Receive>(spec.state_fd, m_cluster.remotes(), spec.tag, spec.packet_bytes,
                                                  spec.state_bytes, *spec.condition, *spec.updates, spec.action,
                                                  m_cluster.self().value, m_cluster.local().port());
      break;
    case RoutineSpec::Kind::TIMEOUT: {
      // The timer runs from registration where the kernel can run a syscall program for it. Elsewhere the first
      // matching packet arms it, and the registration logs that once.
      const bool arm = xdp::syscall_programs_supported();
      slot = target.emplace_program<xdp::Timeout>(spec.state_fd, m_cluster.remotes(), spec.tag, spec.timeout_ns,
                                                  spec.packet_bytes, spec.state_bytes, *spec.condition,
                                                  *spec.expiry_updates, *spec.updates, spec.action,
                                                  m_cluster.self().value, m_cluster.local().port(), arm);

      if (arm) {
        try {
          target.program_at<xdp::Timeout>(slot).arm();
        } catch (...) {
          target.remove(slot);  // a routine nobody holds a handle to would otherwise stay in its slot
          throw;
        }
      } else {
        Logger::get().warning(
            "timeout_kernel: the kernel's probe refused syscall programs (Linux 5.14's; a kernel that loads the timer map has them); the timer is armed by the first matching packet, so a peer silent from the start is not detected");
      }
      break;
    }
    case RoutineSpec::Kind::QUORUM:
      throw LogicError(
          ErrorCode::BAD_ARGUMENT,
          "XdpOffload::install: a Quorum routine goes through install_quorum (its handle is the quorum's)");
  }

  return OffloadHandle(*this, slot, target.generation_of(slot));
}

xdp::QuorumHandle XdpOffload::install_quorum(const RoutineSpec &spec) {
  if (spec.kind != RoutineSpec::Kind::QUORUM) [[unlikely]] {
    throw LogicError(ErrorCode::BAD_ARGUMENT, "XdpOffload::install_quorum: not a Quorum routine");
  }
  if (!accepts(spec)) [[unlikely]] {
    throw ConfigError(ErrorCode::PLANE_UNSUPPORTED, "the XDP offload cannot take a Quorum routine");
  }

  xdp::Dispatcher &target = dispatcher();
  const std::size_t slot =
      target.emplace_program<xdp::Quorum>(spec.state_fd, m_cluster, spec.tag, spec.min_quorum, spec.packet_bytes,
                                          spec.state_bytes, *spec.condition, *spec.updates, *spec.key, spec.rounds);
  return xdp::QuorumHandle(target, slot, target.generation_of(slot));
}

bool XdpOffload::names(const OffloadHandle &handle) const noexcept {
  return m_attached != nullptr && m_attached->holds(handle.slot(), handle.generation());
}

void XdpOffload::remove(const OffloadHandle &handle) {
  if (!names(handle)) {
    throw LogicError(
        ErrorCode::STALE_OFFLOAD_HANDLE,
        fmt::format(
            "offload handle: slot {} holds no routine of generation {} (removed already, or the handle names none)",
            handle.slot(), handle.generation()));
  }
  m_attached->remove(handle.slot());
}

std::unique_ptr<Offload> make_xdp_offload(std::function<xdp::Dispatcher &()> dispatcher, system::Cluster &cluster) {
  return std::make_unique<XdpOffload>(std::move(dispatcher), cluster);
}

}  // namespace commpass::backends
