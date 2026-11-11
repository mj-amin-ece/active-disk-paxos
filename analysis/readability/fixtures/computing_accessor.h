#pragma once
#include <atomic>
#include <cstddef>

/*
 * A counter whose one-line bodies compute: they are not trivial accessors.
 * The tests use it.
 */

/** A documented class. */
class Counter {
 public:
  [[nodiscard]] std::size_t next() const { return m_count + 1; }

  [[nodiscard]] int level() const { return m_level.load(); }

 private:
  std::size_t m_count{0};
  std::atomic<int> m_level{0};
};
