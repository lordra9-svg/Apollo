/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
#include "../tests_common.h"

#include <src/video.h>

#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace {
  video::display_recovery_env_t recovery_env(std::function<std::string()> mapped_output, std::function<std::vector<std::string>()> display_names) {
    video::display_recovery_env_t env;
    env.has_configured_output = true;
    env.mapped_output_name = std::move(mapped_output);
    env.display_names = std::move(display_names);
    env.sleep_for = [](std::chrono::milliseconds) {};
    env.now = [] { return std::chrono::steady_clock::time_point {}; };
    return env;
  }
}  // namespace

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

TEST(VideoPinnedDisplay, RecoveryKeepsPinWhenPinnedDisplayReturnsAfterQOnlyInitialRefresh) {
  int enumerations = 0;
  auto env = recovery_env(
    [] { return std::string {}; },
    [&enumerations] {
      ++enumerations;
      if (enumerations <= 10) {
        return std::vector<std::string> {"Q"};
      }
      return std::vector<std::string> {"Q", "P"};
    }
  );

  std::vector<std::string> display_names {"P"};
  int display_p = 0;
  bool display_pinned = true;
  video::recover_display_with_env(display_names, display_p, display_pinned, "P", "P", [] { return true; }, env);

  ASSERT_EQ(display_p, 1);
  ASSERT_EQ(display_names[display_p], "P");
  EXPECT_TRUE(display_pinned);
}

TEST(VideoPinnedDisplay, RecoveryKeepsPinWhenPinnedDisplayReturnsUnderNewNameWithOtherFirst) {
  int enumerations = 0;
  auto env = recovery_env(
    [] { return std::string {"R"}; },
    [&enumerations] {
      ++enumerations;
      if (enumerations <= 10) {
        return std::vector<std::string> {"Q"};
      }
      return std::vector<std::string> {"Q", "R"};
    }
  );

  std::vector<std::string> display_names {"P"};
  int display_p = 0;
  bool display_pinned = true;
  video::recover_display_with_env(display_names, display_p, display_pinned, "P", "P", [] { return true; }, env);

  ASSERT_EQ(display_p, 1);
  ASSERT_EQ(display_names[display_p], "R");
  EXPECT_TRUE(display_pinned);
}

TEST(VideoPinnedDisplay, WaitRestoresPinWhenTargetAlreadyPresentOrRemainsSelected) {
  auto env = recovery_env(
    [] { return std::string {"R"}; },
    [] { return std::vector<std::string> {"R", "Q"}; }
  );

  {
    std::vector<std::string> names {"R", "Q"};
    int display_p = 0;
    bool display_pinned = false;
    video::wait_for_display_with_env(names, display_p, display_pinned, true, "P", true, [] { return false; }, env);
    EXPECT_TRUE(display_pinned);
  }
  {
    std::vector<std::string> names {"R"};
    int display_p = 0;
    bool display_pinned = false;
    video::wait_for_display_with_env(names, display_p, display_pinned, true, "P", false, [] { return false; }, env);
    EXPECT_TRUE(display_pinned);
  }
  {
    std::vector<std::string> names {"Q"};
    int display_p = 0;
    bool display_pinned = true;
    video::wait_for_display_with_env(names, display_p, display_pinned, true, "P", false, [] { return false; }, env);
    EXPECT_FALSE(display_pinned);
  }
}
