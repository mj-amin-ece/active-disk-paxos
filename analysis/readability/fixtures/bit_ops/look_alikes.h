#pragma once
#include <cstdint>
#include <iostream>
#include <vector>

/*
 * A fixture of the bit-operation check: nothing here is a bit operation, so the check finds nothing.
 */

struct Foo {
  ~Foo() { std::cout << "gone" << '\n'; }
  std::vector<std::vector<int>> rows;
};

inline void print(int x) { std::cout << x << '\n'; }

inline int product(int a, int b) { return a * b; }

inline int doubled(int n) { return n * 2; }

inline bool both(bool a, bool b) { return a && b; }

inline int *address(int &x) { return &x; }

enum class Flag : unsigned { A = 1, B = 2 };
inline Flag joined(Flag a, Flag b) { return static_cast<Flag>(static_cast<unsigned>(a) | static_cast<unsigned>(b)); }  // enum flags joined
