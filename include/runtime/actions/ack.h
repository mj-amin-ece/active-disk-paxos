#pragma once

#include "backends/backend.h"
#include "runtime/actions/routine.h"
#include "utils/types.h"

/*
 * The ack routine (layer 8, runtime): a receive that sends the frame back to its sender once its condition held
 * and its update ran, the `ack` of the programming model. The routine table runs it after the receives and the
 * quorums of the frame's tag; the backend it sends through is the instance's.
 */

namespace commpass::actions {

/** The ack routine: on a frame whose condition holds, the update runs and the frame goes back to its sender. */
class Ack : public Routine {
 private:
  backends::Backend &m_backend;

 public:
  /** An ack over `Payload`: the routine's condition and update (`args`, as `Routine`'s typed constructor takes them)
   * and the backend the echo goes through. */
  template<typename Payload, typename... Args>
  explicit Ack(utils::TypeTag<Payload> tag, backends::Backend &backend, Args &&...args)
      : Routine(tag, std::forward<Args>(args)...), m_backend(backend) {}

  /** Run the update on `frame` and send it back to its sender, when its condition holds. */
  void execute(net::Frame<> &frame) {
    if (run_condition(frame)) {
      run_updates(frame);
      m_backend.send(frame.sender(), frame.packet());
    }
  }
};

static_assert(IsRoutine<Ack>);

}  // namespace commpass::actions
