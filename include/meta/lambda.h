#pragma once
#include "net/frame.h"
#include "net/position.h"
#include "utils/types.h"

#include <cstdint>
#include <functional>

/*
 * The user-space routines' callable shapes (layer 5, meta): a condition takes the sender's position and the
 * payload and says whether the routine acts; an update takes them and acts. The routine table checks a lambda
 * against these.
 */

namespace commpass::meta {

template<typename Func, typename Signature>
struct has_signature;

template<typename Func, typename Return, typename... Args>
struct has_signature<Func, Return(Args...)> {
  static constexpr bool value = std::is_invocable_r_v<Return, Func, Args...>;
};

template<typename Func, typename Signature>
static constexpr bool has_signature_v = has_signature<Func, Signature>::value;

template<typename Signature>
struct lambda;

template<typename Result, typename... Args>
struct lambda<Result(Args...)> {
  using type = std::function<Result(Args...)>;
};

template<typename Signature>
using lambda_t = lambda<Signature>::type;

template<typename Param>
using ConditionSignature = bool(net::Position, const Param &);
template<typename Param>
using UpdateSignature = void(net::Position, Param &);

/** The update's second form: the frame the payload rode in on as a third parameter, for a routine that takes it. */
template<typename Param>
using UpdateWithFrameSignature = void(net::Position, Param &, net::Frame<> &);

template<typename Param>
using ConditionLambda = meta::lambda_t<ConditionSignature<Param>>;
template<typename Param>
using UpdateLambda = meta::lambda_t<UpdateSignature<Param>>;

/** A round key's shape: the value a keyed quorum selects its tally by, read from the payload. */
template<typename Param>
using KeySignature = std::uint64_t(const Param &);
template<typename Param>
using KeyLambda = meta::lambda_t<KeySignature<Param>>;

template<typename Func, typename Param>
concept is_condition = has_signature<Func, ConditionSignature<Param>>::value || utils::is_bool_v<Func>;

/** An update over `Param`: `(net::Position, Param &)`, or `(net::Position, Param &, net::Frame<> &)` when it wants the
 * frame. */
template<typename Func, typename Param>
concept is_update =
    has_signature<Func, UpdateSignature<Param>>::value || has_signature<Func, UpdateWithFrameSignature<Param>>::value;

/** Whether an update declares the frame as its third parameter: what the routine's transform branches on. */
template<typename Func, typename Param>
concept takes_frame = has_signature<Func, UpdateWithFrameSignature<Param>>::value;

/** A callable that reads a round key from a payload: `std::uint64_t(const Param &)`. */
template<typename Func, typename Param>
concept round_key = has_signature<Func, KeySignature<Param>>::value;

}  // namespace commpass::meta
