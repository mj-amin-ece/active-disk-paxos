#include "mem/buffer.h"
#include "utils/error.h"

#include <array>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

using commpass::mem::ViewBuffer;

// A slice past the end of a view throws `LogicError` (`out-of-range`). An unchecked std::span::subspan would hand
// out memory past the slot. The view's accessors are final and inline and its slice is inline, because the slice is
// on the message plane's hot path. The tests below pin the bounds check and its code.
TEST(ViewBuffer, SliceBeyondTheEndIsRefused) {
  std::array<std::uint8_t, 8> bytes{};
  const ViewBuffer view(bytes.data(), bytes.size());

  EXPECT_THROW(
      {
        ViewBuffer past = view.slice(4, 5);
        past[4] = 1;  // never reached: slice throws before a write past the array can be handed out
      },
      commpass::LogicError);
  EXPECT_THROW((void) view.slice(9, 0), commpass::LogicError);

  try {
    (void) view.slice(6, 4);
    FAIL() << "a slice past the end must throw";
  } catch (const commpass::LogicError &e) {
    EXPECT_EQ(e.code(), commpass::ErrorCode::OUT_OF_RANGE);
  }
}

TEST(ViewBuffer, SliceAtTheEndIsEmpty) {
  std::array<std::uint8_t, 8> bytes{};
  const ViewBuffer view(bytes.data(), bytes.size());
  EXPECT_EQ(view.slice(8, 0).size(), 0U);
  EXPECT_EQ(view.slice(2, 6).size(), 6U);
  EXPECT_EQ(view.slice(0, 8).data(), bytes.data());
}

// split(0) throws `LogicError` (`bad-argument`) instead of dividing by zero, which would raise SIGFPE.
TEST(ViewBuffer, SplitIntoZeroPartsIsRefused) {
  std::array<std::uint8_t, 16> storage{};
  const commpass::mem::ViewBuffer view(storage.data(), storage.size());
  EXPECT_THROW((void) view.split(0), commpass::LogicError);
}
