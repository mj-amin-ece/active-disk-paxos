#include "counting_new.h"

#include <atomic>
#include <cstdlib>
#include <gtest/gtest.h>
#include <memory>
#include <new>

// The global operator new, replaced to count: a test pins the register engine's hot path allocation-free per batch.
// malloc and free underneath, as the library's default. The nothrow, array and sized variants of the standard library
// forward to these two; the aligned ones are their own and uncounted. Off under a sanitizer, whose own interceptors
// own the operators.
namespace {
std::atomic<std::uint64_t> g_allocations{0};
}  // namespace

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
void *operator new(std::size_t size) {
  g_allocations.fetch_add(1, std::memory_order_relaxed);
  // NOLINTNEXTLINE(cppcoreguidelines-no-malloc): the replacement is malloc's
  if (void *block = std::malloc(size == 0 ? 1 : size)) {
    return block;
  }
  throw std::bad_alloc();
}

void *operator new[](std::size_t size) {
  return ::operator new(size);
}

void operator delete(void *block) noexcept {
  std::free(block);
}  // NOLINT(cppcoreguidelines-no-malloc)

void operator delete[](void *block) noexcept {
  ::operator delete(block);
}

void operator delete(void *block, std::size_t /*unused*/) noexcept {
  ::operator delete(block);
}

void operator delete[](void *block, std::size_t /*unused*/) noexcept {
  ::operator delete(block);
}

#define COMMPASS_COUNTING_NEW 1
#else
#define COMMPASS_COUNTING_NEW 0
#endif

namespace test_support {
std::uint64_t allocations() noexcept {
  return g_allocations.load(std::memory_order_relaxed);
}

bool counting() noexcept {
  return COMMPASS_COUNTING_NEW != 0;
}
}  // namespace test_support

// The counter counts: one allocation for one make_unique (what the engine's
// allocation-free pin reads).
TEST(CountingNew, CountsAnAllocation) {
  if (!test_support::counting()) {
    GTEST_SKIP() << "the counting operator new is off under a sanitizer";
  }

  const std::uint64_t before = test_support::allocations();
  const auto one = std::make_unique<int>(1);
  EXPECT_EQ(test_support::allocations() - before, 1U);
  EXPECT_EQ(*one, 1);
}
