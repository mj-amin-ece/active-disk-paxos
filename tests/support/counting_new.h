#pragma once

#include <cstdint>

// The process's allocation count: tests/unit/runtime/counting_new_test.cpp replaces the global operator new to
// count every allocation. A hot path pinned allocation-free reads the counter before and after one cycle. Under a
// sanitizer the replacement is off and `counting` says so, so the test skips instead of lying.
namespace test_support {
std::uint64_t allocations() noexcept;
bool counting() noexcept;
}  // namespace test_support
