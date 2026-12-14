/**
 * @file tests/unit/test_even_dimension.cpp
 * @brief Odd client viewports are rounded to even dimensions for 4:2:0 encoding.
 */
#include "src/video.h"

#include <gtest/gtest.h>

TEST(EvenDimension, RoundsOddDownAndLeavesEvenAndSmallValues) {
  EXPECT_EQ(video::even_dimension(1179), 1178);
  EXPECT_EQ(video::even_dimension(2190), 2190);
  EXPECT_EQ(video::even_dimension(1178), 1178);
  EXPECT_EQ(video::even_dimension(1), 1);
  EXPECT_EQ(video::even_dimension(0), 0);
  EXPECT_EQ(video::even_dimension(-3), -3);
}
