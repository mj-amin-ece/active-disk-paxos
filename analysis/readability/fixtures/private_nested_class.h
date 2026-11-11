#pragma once
#include <cstddef>

/*
 * A private nested class: its members are public within it but no reader outside the enclosing class can reach
 * them, so they need no block. The tests use it.
 */

/** A documented class with a private helper type. */
class Outer {
 public:
  /** Run the thing. */
  void run();

 private:
  struct Helper {
    void step();
    [[nodiscard]] std::size_t count() const;
  };

  Helper m_helper;
};
