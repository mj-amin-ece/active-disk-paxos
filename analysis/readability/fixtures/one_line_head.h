#pragma once
// the counter

#include <cstddef>

/** A documented class. */
class Counter {
 public:
  /** The count. */
  [[nodiscard]] std::size_t count() const { return m_count; }

 private:
  std::size_t m_count{0};
};
