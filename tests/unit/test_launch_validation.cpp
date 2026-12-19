/**
 * @file tests/unit/test_launch_validation.cpp
 * @brief Validation of client launch/resume rikey and rikeyid parameters.
 */
#include "../tests_common.h"

#include <cstdint>
#include <src/nvhttp.h>

TEST(LaunchValidationTest, AcceptsExactRiKey) {
  crypto::aes_t key;
  ASSERT_TRUE(nvhttp::parse_rikey("00112233445566778899aabbccddeeff", key));
  ASSERT_EQ(key.size(), 16u);
  EXPECT_EQ(key.front(), 0x00);
  EXPECT_EQ(key[1], 0x11);
  EXPECT_EQ(key.back(), 0xff);
}

TEST(LaunchValidationTest, RejectsMalformedRiKey) {
  crypto::aes_t key;
  EXPECT_FALSE(nvhttp::parse_rikey("", key));
  EXPECT_FALSE(nvhttp::parse_rikey("00112233445566778899aabbccddee", key));
  EXPECT_FALSE(nvhttp::parse_rikey("00112233445566778899aabbccddeeff00", key));
  EXPECT_FALSE(nvhttp::parse_rikey("00112233445566778899aabbccddeefg", key));
  EXPECT_FALSE(nvhttp::parse_rikey("00112233445566778899aabbccddeef ", key));
}

TEST(LaunchValidationTest, ParsesRiKeyIdAsSignedOrUnsignedDecimal) {
  std::uint32_t value = 1;
  ASSERT_TRUE(nvhttp::parse_rikeyid("0", value));
  EXPECT_EQ(value, 0u);
  ASSERT_TRUE(nvhttp::parse_rikeyid("4294967295", value));
  EXPECT_EQ(value, 0xffffffffu);
  ASSERT_TRUE(nvhttp::parse_rikeyid("-1", value));
  EXPECT_EQ(value, 0xffffffffu);
  ASSERT_TRUE(nvhttp::parse_rikeyid("-2147483648", value));
  EXPECT_EQ(value, 0x80000000u);

  value = 42;
  EXPECT_FALSE(nvhttp::parse_rikeyid("", value));
  EXPECT_FALSE(nvhttp::parse_rikeyid("-", value));
  EXPECT_FALSE(nvhttp::parse_rikeyid("12x", value));
  EXPECT_FALSE(nvhttp::parse_rikeyid("4294967296", value));
  EXPECT_FALSE(nvhttp::parse_rikeyid("-2147483649", value));
  EXPECT_FALSE(nvhttp::parse_rikeyid("00000000001", value));
  EXPECT_EQ(value, 42u);
}
