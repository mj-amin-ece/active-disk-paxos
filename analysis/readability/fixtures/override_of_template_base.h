#pragma once
#include <cstddef>

/*
 * A class deriving from a class template's specialisation: the base's declarations live on the primary template,
 * which the walker must reach — a documented virtual exempts the override, an undocumented one does not. The tests
 * use it.
 */

/** A documented template base: `data` documented, `size` not. */
template<typename T>
class Base {
 public:
  virtual ~Base() = default;
  /** The elements. */
  [[nodiscard]] virtual T *data() = 0;
  [[nodiscard]] virtual std::size_t size() const = 0;
};

/** A documented derived class over `Base<int>`. */
class Derived : public Base<int> {
 public:
  [[nodiscard]] int *data() override;
  [[nodiscard]] std::size_t size() const override;
};
