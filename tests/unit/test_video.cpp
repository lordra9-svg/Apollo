/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
#include "../tests_common.h"

#include <src/video.h>

struct EncoderTest: PlatformTestSuite, testing::WithParamInterface<video::encoder_t *> {
  void SetUp() override {
    auto &encoder = *GetParam();
    if (!video::validate_encoder(encoder, false)) {
      // Encoder failed validation,
      // if it's software - fail, otherwise skip
      if (encoder.name == "software") {
        FAIL() << "Software encoder not available";
      } else {
        GTEST_SKIP() << "Encoder not available";
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
  EncoderVariants,
  EncoderTest,
  testing::Values(
#if !defined(__APPLE__)
    &video::nvenc,
#endif
#ifdef _WIN32
    &video::amdvce,
    &video::quicksync,
#endif
#ifdef __linux__
    &video::vaapi,
#endif
#ifdef __APPLE__
    &video::videotoolbox,
#endif
    &video::software
  ),
  [](const auto &info) {
    return std::string(info.param->name);
  }
);

TEST_P(EncoderTest, ValidateEncoder) {
  // todo:: test something besides fixture setup
}

TEST(VideoPinnedDisplay, PinnedGraceAppliesOnlyToTrackedPinnedDisplay) {
  // Inactive configured output P while P is the current pinned display.
  EXPECT_TRUE(video::pinned_refresh_applies(true, "", "P", true));
  // User switched to Q, P inactive: Q must not receive the pinned grace window.
  EXPECT_FALSE(video::pinned_refresh_applies(true, "", "Q", false));
  // Configured output active and matching the current display.
  EXPECT_TRUE(video::pinned_refresh_applies(true, "P", "P", false));
  // Switched away while the configured output is active.
  EXPECT_FALSE(video::pinned_refresh_applies(true, "P", "Q", true));
  // No configured output: never pinned.
  EXPECT_FALSE(video::pinned_refresh_applies(false, "P", "P", true));
}

TEST(VideoPinnedDisplay, DirectOpenClassification) {
  EXPECT_TRUE(video::is_pinned_selection(true, "P", "P"));
  EXPECT_FALSE(video::is_pinned_selection(true, "P", "Q"));
  EXPECT_FALSE(video::is_pinned_selection(true, "", "P"));
  EXPECT_FALSE(video::is_pinned_selection(false, "P", "P"));
}

TEST(VideoPinnedDisplay, RecoveryFindsPinnedDisplayAfterQOnlyEnumeration) {
  // Q-only initial refresh must not lose the pin before P returns.
  EXPECT_FALSE(video::find_display_recovery_index(true, "P", "", {"Q"}).has_value());
  const auto index = video::find_display_recovery_index(true, "P", "", {"Q", "P"});
  ASSERT_TRUE(index.has_value());
  EXPECT_EQ(*index, 1);
  EXPECT_EQ(video::display_recovery_target(true, "P", ""), "P");
}

TEST(VideoPinnedDisplay, RecoveryFollowsRenamedPinnedDisplayWithOtherFirst) {
  const auto index = video::find_display_recovery_index(true, "P", "R", {"Q", "R"});
  ASSERT_TRUE(index.has_value());
  EXPECT_EQ(*index, 1);
  EXPECT_EQ(video::display_recovery_target(true, "P", "R"), "R");
  // Unpinned selections still recover by their exact name.
  EXPECT_EQ(video::display_recovery_target(false, "P", "R"), "P");
  const auto unpinned_index = video::find_display_recovery_index(false, "P", "R", {"Q", "P", "R"});
  ASSERT_TRUE(unpinned_index.has_value());
  EXPECT_EQ(*unpinned_index, 1);
}
