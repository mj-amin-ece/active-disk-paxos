#pragma once
#include <cstddef>

/*
 * An override whose nearest declaring ancestor is two levels up and undocumented: the middle class redeclares
 * nothing, so the exemption must not come from it. Both the root's virtual and the override need a block. The tests
 * use it.
 */

/** A documented root whose virtual is not. */
class Root {
 public:
  virtual ~Root() = default;
  [[nodiscard]] virtual std::size_t size() const = 0;
};

/** A documented middle class that redeclares nothing. */
class Base : public Root {
 public:
  /** A method of its own. */
  void run();
};

/** A documented derived class. */
class Derived : public Base {
 public:
  [[nodiscard]] std::size_t size() const override;
};
