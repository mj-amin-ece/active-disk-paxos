#pragma once
#include <cstddef>

/*
 * A counter: what this fixture is for.
 * Layer 0 of nothing; the tests use it.
 */

namespace fx {

/** A documented class. */
class Counter {
 public:
  /** Reset the count to zero. */
  void reset();

  /** The count. */
  [[nodiscard]] std::size_t count() const { return m_count; }

 private:
  std::size_t m_count{0};
};

/** A documented free function. */
int twice(int value);

}  // namespace fx
