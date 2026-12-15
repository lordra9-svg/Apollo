/**
 * @file tests/unit/test_config_parsers.cpp
 * @brief Small value parsers used when reading sunshine.conf.
 */
#include <array>
#include <cstdint>
#include <string>

#include "../tests_common.h"

#include <src/config.h>
#include <src/utility.h>

namespace {
  bool parse_bool(std::string value) {
    return config::to_bool(value);
  }
}  // namespace

TEST(ConfigParserTests, BooleansIgnoreCase) {
  for (const auto *value : {"true", "True", "TRUE", "yes", "YES", "Enabled", "ENABLE", "On", "1"}) {
    EXPECT_TRUE(parse_bool(value)) << value;
  }
  for (const auto *value : {"false", "False", "NO", "Off", "disabled", "0", ""}) {
    EXPECT_FALSE(parse_bool(value)) << value;
  }
}

TEST(ConfigParserTests, FecPercentageAcceptsZeroToDisableFec) {
  EXPECT_EQ(config::fec_percentage_range.first, 0);
  EXPECT_EQ(config::fec_percentage_range.second, 255);
}

TEST(ConfigParserTests, HexDecodesWithinTheTargetSize) {
  EXPECT_EQ(util::from_hex<std::uint32_t>("12345678"), 0x12345678U);
  EXPECT_EQ(util::from_hex<std::uint32_t>("ff"), 0xffU);
  EXPECT_EQ(util::from_hex<std::uint32_t>("FfEe"), 0xffeeU);
}

TEST(ConfigParserTests, HexWithOddDigitsReadsALeadingZero) {
  EXPECT_EQ(util::from_hex<std::uint32_t>("abc"), 0xabcU);
  EXPECT_EQ(util::from_hex<std::uint32_t>("1"), 0x1U);
}

TEST(ConfigParserTests, HexLongerThanTheTargetKeepsTheLowBytes) {
  // A value such as "0x123456789abcdef0" in an integer option used to write
  // past the decoder's buffer.
  EXPECT_EQ(util::from_hex<std::uint32_t>("123456789abcdef0"), 0x9abcdef0U);
  EXPECT_EQ(util::from_hex<std::uint8_t>("123456789abcdef0123456789abcdef0"), 0xf0U);
  const auto bytes = util::from_hex<std::array<std::uint8_t, 2>>("00112233", true);
  EXPECT_EQ(bytes[0], 0x22);
  EXPECT_EQ(bytes[1], 0x33);
}
