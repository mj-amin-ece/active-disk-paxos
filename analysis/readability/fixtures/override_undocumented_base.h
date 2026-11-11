#pragma once
#include <cstddef>

/*
 * A derived class overriding an UNDOCUMENTED virtual: the override inherits no contract, so it needs a block of its
 * own, and the base's virtual needs one too. The tests use it.
 */

/** A documented base whose virtual is not. */
class Base {
 public:
  virtual ~Base() = default;
  [[nodiscard]] virtual std::size_t size() const = 0;
};

/** A documented derived class. */
class Derived : public Base {
 public:
  [[nodiscard]] std::size_t size() const override;
};
