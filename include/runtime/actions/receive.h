#pragma once

#include "meta/lambda.h"
#include "runtime/actions/routine.h"

/*
 * The receive routine (layer 8, runtime): the condition checked on every frame of its tag and the update run when
 * it holds, the `receive` of the programming model. The raw form over the untyped frame is the register engine's,
 * which reads its own header before choosing a body shape.
 */

namespace commpass::actions {

/** The receive routine: the update runs on every frame whose condition holds. */
class Receive : public Routine {
 public:
  /** A receive over `Payload`: `args` are the routine's condition and update, as `Routine`'s typed constructor takes
   * them. */
  template<typename Payload, typename... Args>
  explicit Receive(utils::TypeTag<Payload> tag, Args &&...args) : Routine(tag, std::forward<Args>(args)...) {}

  /**
   * Raw variant over the untyped Frame<> (library-internal): for a subsystem that dispatches on the packet's own
   * bytes before choosing a payload type. The register engine reads the kind field of its own wire header and picks
   * the body shape from it, which a single fixed Payload cannot express.
   *
   * \param condition Condition function over the raw message.
   * \param update Update function over the raw message.
   */
  Receive(meta::ConditionLambda<net::Frame<>> condition, meta::UpdateLambda<net::Frame<>> update)
      : Routine(std::move(condition), std::move(update)) {}

  /** Run the update on `frame` when its condition holds. */
  void execute(net::Frame<> &frame) {
    if (run_condition(frame)) {
      run_updates(frame);
    }
  }
};

static_assert(IsRoutine<Receive>);

}  // namespace commpass::actions
