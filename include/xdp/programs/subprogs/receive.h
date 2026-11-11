#pragma once

#include "meta/condition.h"
#include "meta/receive_action.h"
#include "meta/update.h"
#include "system/system.h"
#include "xdp/programs/subprogram.h"

#include <span>

/*
 * The receive routine's program (layer 6, xdp): the kernel-side `receive_kernel` and `ack_kernel`. A condition over
 * the packet and the state, the updates, and the verdict (pass, drop, or echo back). Generated per registration.
 */

namespace commpass::xdp {

/**
 * The receive routine's program. On each packet it:
 * 1. Passes on whatever is not a commpass frame of the routine's payload type from a member of the cluster.
 * 2. Checks the condition over the packet and the state, and passes the packet on when it does not hold.
 * 3. Runs the updates on the payload and the state.
 * 4. Gives the verdict: drop the packet at once, pass it to the next sub-program, or send it back out (XDP_TX).
 */
class Receive : public SubProgram {
 public:
  /**
   * Generate the program's C source: a public seam so a test can read what is generated.
   * \param self_position this node's position, the sender an echo (RETX) names.
   * \param local_port this process's identity port: the routine acts on the frames addressed to it only.
   */
  [[nodiscard]] static gen::CodeBuilder generate_code(int state_fd, std::span<const system::RemoteSystem> remotes,
                                                      std::uint16_t tag, std::size_t packet_size,
                                                      std::size_t state_size, const meta::Condition &condition,
                                                      const meta::Updates &updates, meta::ReceiveAction action,
                                                      std::uint16_t self_position, std::uint16_t local_port) noexcept;

  /**
   * Build the receive routine's program: validate the condition and the updates (\see checked), generate the source
   * and compile it.
   * \param remotes the cluster's discovered remotes. The routine acts on a frame only when the sender position in its
   * header names a remote whose endpoint is the frame's source.
   * \param tag the payload type's tag (`meta::tag_of<P>()`): the routine sees the frames of its type only.
   */
  explicit Receive(int state_fd, std::span<const system::RemoteSystem> remotes, std::uint16_t tag,
                   std::size_t packet_size, std::size_t state_size, const meta::Condition &condition,
                   const meta::Updates &updates, meta::ReceiveAction action, std::uint16_t self_position,
                   std::uint16_t local_port);
};

}  // namespace commpass::xdp
