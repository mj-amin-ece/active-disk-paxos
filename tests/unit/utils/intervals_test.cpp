#include "utils/intervals.h"

#include <gtest/gtest.h>
#include <stdexcept>

using namespace commpass::utils;

TEST(Utils, IntervalToString) {
  std::vector<int> interval1{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  std::vector<int> interval2{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13, 14, 15, 16, 17, 18, 19, 20};
  std::vector<int> interval3{1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 12, 13, 14, 15,
                             16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30};

  EXPECT_EQ(interval_to_string(interval1), "1-10");
  EXPECT_EQ(interval_to_string(interval2), "1-10,12-20");
  EXPECT_EQ(interval_to_string(interval3), "1-10,12-20,22-30");

  std::vector<int> interval4{};
  std::vector<int> interval5{1, 8, 2};
  std::vector<int> interval6{1, 2};

  EXPECT_EQ(interval_to_string(interval4), "");
  EXPECT_EQ(interval_to_string(interval5), "1-2,8");
  EXPECT_EQ(interval_to_string(interval6), "1-2");
}

TEST(Utils, StringToInterval) {
  const std::vector<int> interval1{1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  const std::vector<int> interval2{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 13, 14, 15, 16, 17, 18, 19, 20};
  const std::vector<int> interval3{1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 12, 13, 14, 15,
                                   16, 17, 18, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 30};
  const std::vector<int> interval4{11};

  EXPECT_EQ(string_to_interval("1-10"), interval1);
  EXPECT_EQ(string_to_interval("1-10,12-20"), interval2);
  EXPECT_EQ(string_to_interval("1-10,12-20,22-30"), interval3);
  EXPECT_EQ(string_to_interval("11"), interval4);
}

TEST(Utils, InvertIntervalString) {
  EXPECT_EQ(invert_interval("1-5,8-10,12,15", 0, 15), "0,6-7,11,13-14");
}

// The size_t instantiation with min_val = 0 is the one the core isolation uses. A sentinel of `min_val - 1` would
// wrap to SIZE_MAX there, so the inversion must not depend on one.
TEST(Intervals, InvertSizeTFromZero) {
  using Values = std::vector<std::size_t>;
  EXPECT_EQ(invert_interval(Values{1, 2}, std::size_t{0}, std::size_t{4}), (Values{0, 3, 4}));
  EXPECT_EQ(invert_interval(Values{0, 1}, std::size_t{0}, std::size_t{3}), (Values{2, 3}));
  EXPECT_EQ(invert_interval(Values{}, std::size_t{0}, std::size_t{2}), (Values{0, 1, 2}));
  EXPECT_EQ(invert_interval(Values{0, 1, 2}, std::size_t{0}, std::size_t{2}), (Values{}));
}

// The two refusals of the parse, both thrown by `std::stoi`.
TEST(Utils, StringToIntervalRefusesANonNumberAndANumberPastInt) {
  EXPECT_THROW((void) string_to_interval("1-x"), std::invalid_argument);
  EXPECT_THROW((void) string_to_interval("99999999999"), std::out_of_range);
}
