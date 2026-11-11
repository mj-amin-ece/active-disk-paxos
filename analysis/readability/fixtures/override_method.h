#pragma once
#include <cstddef>

/*
 * A derived class overriding a documented virtual: the override inherits the contract and needs no block of its own.
 * The tests use it.
 */

/** A documented base. */
class Base {
 public:
  virtual ~Base() = default;
  /** The size. */
  [[nodiscard]] virtual std::size_t size() const = 0;
};

/** A documented derived class. */
class Derived : public Base {
 public:
  [[nodiscard]] std::size_t size() const override;
};
