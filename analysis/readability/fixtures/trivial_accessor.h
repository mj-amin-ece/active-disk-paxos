#pragma once
#include <cstddef>

/*
 * A counter whose accessor is trivial: a one-line body returning a member.
 * The tests use it.
 */

/** A documented class. */
class Counter {
 public:
  [[nodiscard]] std::size_t count() const { return m_count; }

 private:
  std::size_t m_count{0};
};
