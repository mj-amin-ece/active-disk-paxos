#pragma once

/*
 * A detail namespace and defaulted members: none of them needs a doc block.
 * The tests use it.
 */

namespace fx::detail {
void helper();
}  // namespace fx::detail

namespace {
void anonymous_helper();
}  // namespace

/** A documented class. */
class Token {
 public:
  Token() = default;
  ~Token() = default;
  Token(const Token &) = default;
  Token &operator=(const Token &) = delete;
};
