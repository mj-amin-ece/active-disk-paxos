#pragma once

#include "meta/condition.h"
#include "meta/update.h"
#include "system/system.h"
#include "xdp/programs/subprogram.h"
#include "xdp/programs/subprogs/receive.h"

#include <span>

/*
 * The timeout routine's program (layer 6, xdp): the kernel-side `timeout_kernel`. A kernel timer is armed at
 * registration by a syscall program the kernel runs once, re-armed by matching packets, and its expiry runs updates
 * on the state. An echo (RETX) swaps its addresses like the receive program's. Generated per registration.
 */

namespace commpass::xdp {

/**
 * The timeout routine's program: a kernel `bpf_timer` that matching packets re-arm and whose expiry runs updates on
 * the shared state. It is the kernel-side twin of the user-space `timeout` routine.
 *
 * The timer is armed at registration: the object carries a `SEC("syscall")` program, `arm`, which `arm()` runs once
 * through `BPF_PROG_RUN`. A peer that never sends is therefore suspected after one window. On a kernel without
 * syscall programs (older than 5.14) the program is not generated and the first matching packet arms the timer.
 *
 * On each matching packet (the condition is over the packet and the state):
 * 1. `packet_updates` run (a counter stamped into the state, say).
 * 2. The timer is re-armed to now + `timeout_ns`.
 * 3. The program returns the verdict of `action` (the facade's default is DROP). An echo (RETX) swaps the
 *    addresses, the ports and the sender like the receive program's.
 *
 * On expiry, that is after `timeout_ns` with no matching packet, the kernel runs `expiry_updates` in the timer
 * callback and re-arms the timer. A continued silence thus fires once per window. The callback has no packet, so
 * the facade refuses an expiry update that names a payload member.
 *
 * Both the arrivals and the decision run in the kernel. User space only reads the state (a suspected flag or a
 * counter of false positives, say), so its scheduling cannot create a false positive.
 */
class Timeout : public SubProgram {
 private:
  bool m_arms_at_registration;

 public:
  /** Generate the program's C source: a public seam so a test can read what is generated. */
  [[nodiscard]] static gen::CodeBuilder
  generate_code(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                std::uint64_t timeout_ns, std::size_t packet_size, std::size_t state_size,
                const meta::Condition &condition, const meta::Updates &expiry_updates,
                const meta::Updates &packet_updates, meta::ReceiveAction action, std::uint16_t self_position,
                std::uint16_t local_port, bool arm_at_registration) noexcept;

  /**
   * Build the timeout routine's program: validate the condition with each list of updates (\see checked), generate
   * the source and compile it.
   * \param remotes the cluster's discovered remotes. The routine acts on a frame only when the sender position in its
   * header names a remote whose endpoint is the frame's source.
   * \param tag the payload type's tag (`meta::tag_of<P>()`): the routine sees the frames of its type only.
   * \param self_position this node's position: the sender an echo (RETX) names.
   * \param arm_at_registration whether the object carries the `arm` program (`syscall_programs_supported()`), which
   * `arm()` then runs. */
  explicit Timeout(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                   std::uint64_t timeout_ns, std::size_t packet_size, std::size_t state_size,
                   const meta::Condition &condition, const meta::Updates &expiry_updates,
                   const meta::Updates &packet_updates, meta::ReceiveAction action, std::uint16_t self_position,
                   std::uint16_t local_port, bool arm_at_registration);

  /**
   * Arm the timer now: run the object's `arm` program once (`bpf_prog_test_run_opts`), after the registration
   * attached the program (which loaded the object). A no-op when the object carries no `arm` program.
   * \throws `EnvironmentError` (`xdp-setup`) when the program is missing from a loaded object that should carry it, or
   * the run fails or returns non-zero.
   */
  void arm();

  /** Whether the object carries the `arm` program: the timer is armed by `arm()`, not by the first packet. */
  [[nodiscard]] bool arms_at_registration() const noexcept { return m_arms_at_registration; }
};

}  // namespace commpass::xdp
