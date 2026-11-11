#pragma once

#include <cassert>
#include <chrono>
#include <cstddef>
#include <optional>

/*
 * The operation-wide deadline (layer 8, runtime): one absolute expiry computed from a relative timeout, tested
 * between the rounds of a multi-round algorithm and handed to each round's await. The protocol cores
 * (`examples/protocols/abd*_core.h`) use it; it is independent of `register.h` by design.
 */

namespace commpass::registers {

/**
 * An operation-wide time budget for a multi-round algorithm: one absolute expiry point, computed once from a
 * relative timeout, that every round of the operation is measured against.
 *
 * A quorum algorithm is a loop of batches, but a caller's timeout bounds the operation, not each round. Turning the
 * former into the latter is the whole job of this type. Construct it once per operation, test expired() between
 * rounds, and issue every round's wait through await().
 *
 * The reason await() lives here rather than at each call site: Batch::await has two overloads. The one without a
 * duration blocks until the quorum arrives, forever if it never does. An almost-expired budget therefore has two
 * wrong answers and one right one. The wrong ones: call the unbounded overload, or pass a zero or negative
 * remainder that a duration type may not even represent as intended. The right one, which await() picks: the
 * bounded overload with remaining(), a remainder clamped to at least 1 ms. The clamp means an already-expired budget
 * still returns promptly with false instead of never returning; the loop's own expired() check is what actually
 * ends the operation.
 *
 * Deliberately duck-typed and independent of register.h: await() takes any type offering `await(std::size_t)` and
 * `await(std::size_t, std::chrono::milliseconds)`, which registers::Batch<T> does (and a test fake can).
 */
class Deadline {
 public:
  /** The floor remaining() clamps to: \see the class note on the unbounded await. */
  static constexpr std::chrono::milliseconds MIN_WAIT{1};

  /** An unbounded budget: it never expires and never bounds a wait. */
  Deadline() = default;

  /**
   * A budget of `timeout` from now: the absolute expiry is computed here, once.
   * \param timeout the operation's budget, starting now; std::nullopt for an unbounded one.
   */
  explicit Deadline(std::optional<std::chrono::milliseconds> timeout)
      : m_deadline(timeout ? std::optional{std::chrono::steady_clock::now() + *timeout} : std::nullopt) {}

  /** \return whether this budget has an expiry point at all. */
  [[nodiscard]] bool bounded() const { return m_deadline.has_value(); }

  /** \return whether the budget is spent; always false when unbounded. */
  [[nodiscard]] bool expired() const { return m_deadline && std::chrono::steady_clock::now() >= *m_deadline; }

  /**
   * The budget still to spend, floored at MIN_WAIT so an almost-expired (or already expired) budget yields a short
   * wait rather than a nonpositive one.
   *
   * \pre bounded(): an unbounded budget has no remainder to report.
   * \return the time left, never below MIN_WAIT.
   */
  [[nodiscard]] std::chrono::milliseconds remaining() const {
    assert(m_deadline.has_value() && "Deadline::remaining() requires a bounded deadline");
    const auto until =
        std::chrono::duration_cast<std::chrono::milliseconds>(*m_deadline - std::chrono::steady_clock::now());
    return until > MIN_WAIT ? until : MIN_WAIT;
  }

  /**
   * Wait for a round of `batch` under this budget: the unbounded await when this budget is unbounded, the
   * remaining()-bounded one otherwise.
   *
   * \param batch the round to await (anything with Batch's two await overloads).
   * \param successes how many of its operations must succeed.
   * \return what the chosen overload returned: true once `successes` ops succeeded, false iff the budget ran out
   *         first.
   */
  template<typename B>
  bool await(B &batch, std::size_t successes) const {
    if (!m_deadline) {
      return batch.await(successes);
    }
    return batch.await(successes, remaining());
  }

 private:
  std::optional<std::chrono::steady_clock::time_point> m_deadline;
};

}  // namespace commpass::registers
