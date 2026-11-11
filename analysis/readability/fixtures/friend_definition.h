#pragma once
#include <utility>

/*
 * A friend function DEFINED in the class is a free function a reader reaches (by argument-dependent lookup), so it
 * needs a block; a friend declaration only names a function or a class declared elsewhere. The tests use it.
 */

/** A documented class with two friends. */
class Box {
 public:
  /** The value. */
  [[nodiscard]] int value() const { return m_value; }

  friend void swap(Box &left, Box &right) noexcept { std::swap(left.m_value, right.m_value); }

  friend int peek(const Box &box);
  friend class Inspector;

 private:
  int m_value{0};
};
