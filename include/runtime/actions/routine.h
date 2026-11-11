#pragma once
#include "mem/buffer.h"
#include "meta/lambda.h"
#include "net/frame.h"

#include <utility>

/*
 * The routine (layer 8, runtime): a condition and an update over a frame, each the user's typed callable wrapped
 * into one signature over the untyped frame. The table can thus hold routines of every payload type. The three
 * kinds (receive, quorum, ack) derive from it and decide when the update runs; the length gate that makes the
 * typed read safe is the table's.
 */

namespace commpass::actions {

/**
 * A routine class: it has `execute(net::Frame<> &)`. The concept stands in for a virtual method of the base class,
 * so the table calls each kind without a virtual dispatch.
 */
template<typename Class>
concept IsRoutine = requires(Class obj) {
  { obj.execute(std::declval<net::Frame<> &>()) } -> std::same_as<void>;
};

/**
 * The base of every routine: a condition, which says when the routine fires, and an update, which says what it does
 * then. Each kind (`Receive`, `Quorum`, `Ack`) combines the two in its own `execute`.
 */
class Routine {
 private:
  /** The condition's signature over the untyped frame. */
  using PktConditionLambda = meta::ConditionLambda<net::Frame<>>;

  /** The update's signature over the untyped frame. */
  using PktUpdateLambda = meta::UpdateLambda<net::Frame<>>;

  /**
   * The condition. The user's function is wrapped into the signature `bool(net::Position, const net::Frame<> &)`, so
   * the class stores and calls it without a template parameter for the payload type.
   */
  PktConditionLambda m_condition;

  /** The update, wrapped the same way into `void(net::Position, net::Frame<> &)`. */
  PktUpdateLambda m_update;

  /**
   * Wrap the user's condition into a function over the untyped frame. The callable is moved or copied into the
   * wrapper (an init-capture), for the same lifetime reason as in `transform_update_func`.
   *
   * The length gate is the routine table's, once per frame per tag: a routine run through the table never sees a
   * frame shorter than the headers plus sizeof(Payload). Running a routine directly on a short frame throws
   * `LogicError` (`out-of-range`) from get<Payload>().
   */
  template<typename Payload, typename CondFunc>
  static constexpr auto transform_condition_func(CondFunc &&condition) {
    if constexpr (utils::is_bool_v<std::remove_cvref_t<CondFunc>>) {
      // meta::is_condition accepts a plain bool (every frame, or none): the wrapper returns it.
      return [condition](net::Position, const net::Frame<> &) -> bool {
        return condition;
      };
    } else {
      return [condition = std::forward<CondFunc>(condition)](net::Position remote,
                                                             const net::Frame<> &frame) mutable -> bool {
        return condition(remote, frame.get<Payload>());
      };
    }
  }

  /**
   * Wrap the user's update into a function over the untyped frame. The callable is moved or copied into the wrapper
   * (an init-capture), because the wrapper lives in `m_update` long after the registration statement. A reference to
   * the user's lambda, usually a temporary, would dangle and read reused stack memory on every later call.
   *
   * The wrapper has no length check of its own: the routine table's gate runs before any routine (\see
   * transform_condition_func). `run_updates` is not noexcept, so `get<Payload>()` on a short frame run outside the
   * table leaves the caller as a `LogicError` (`out-of-range`).
   */
  template<typename Payload, typename UpdateFunc>
  static constexpr auto transform_update_func(UpdateFunc &&update) {
    return [update = std::forward<UpdateFunc>(update)](net::Position remote, net::Frame<> &frame) mutable {
      if constexpr (meta::takes_frame<UpdateFunc, Payload>) {
        // The frame as the third parameter: the routine may take it.
        update(remote, frame.get<Payload>(), frame);
      } else {
        update(remote, frame.get<Payload>());
      }
    };
  }

 public:
  /** Make a routine from a condition and an update over the untyped frame. */
  Routine(PktConditionLambda condition, PktUpdateLambda update)
      : m_condition(std::move(condition)), m_update(std::move(update)) {}

  /**
   * Make a routine from the user's functions over the payload type, each wrapped into a function over
   * `net::Frame<>`. The first parameter is a tag that lets the compiler deduce `Payload`.
   *
   * \tparam Payload the payload type.
   * \tparam CondFunc the type of the condition.
   * \tparam UpdateFunc the type of the update.
   * \param condition the condition, which must satisfy the concept `meta::is_condition`.
   * \param update the update, which must satisfy the concept `meta::is_update`.
   */
  template<typename Payload, typename CondFunc, typename UpdateFunc>
  Routine(utils::TypeTag<Payload> /*tag*/, CondFunc &&condition, UpdateFunc &&update)
      : Routine(transform_condition_func<Payload>(std::forward<CondFunc>(condition)),
                transform_update_func<Payload>(std::forward<UpdateFunc>(update))) {}

  /**
   * Make a routine whose condition is a constant: it fires on every frame of its tag, or on none.
   *
   * The constant goes through `transform_condition_func` like any other condition. "Every frame" therefore means
   * every frame long enough to be a `Payload`: the routine table drops a shorter one before any routine runs.
   *
   * \tparam Payload the payload type.
   * \tparam ConstantCondValue the value of the condition.
   * \tparam UpdateFunc the type of the update.
   * \param update the update, which must satisfy the concept `meta::is_update`.
   */
  template<typename Payload, bool ConstantCondValue, typename UpdateFunc>
  Routine(utils::TypeTag<Payload> /*tag*/, std::integral_constant<bool, ConstantCondValue> /*constant*/,
          UpdateFunc &&update)
      : Routine(transform_condition_func<Payload>([](net::Position, const Payload &) { return ConstantCondValue; }),
                transform_update_func<Payload>(std::forward<UpdateFunc>(update))) {}

  /** Whether the condition holds for `frame`. */
  [[nodiscard]] bool run_condition(const net::Frame<> &frame) const noexcept {
    return m_condition(frame.sender(), frame);
  }

  /** Run the update on `frame`, which it may modify. */
  void run_updates(net::Frame<> &frame) const { m_update(frame.sender(), frame); }
};

}  // namespace commpass::actions
