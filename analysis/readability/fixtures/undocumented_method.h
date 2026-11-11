#pragma once
#include <cstddef>

/*
 * A counter with an undocumented public method.
 * The tests use it.
 */

/** A documented class. */
class Counter {
 public:
  void reset();

  /** The count. */
  [[nodiscard]] std::size_t count() const { return m_count; }

 private:
  std::size_t m_count{0};
};
