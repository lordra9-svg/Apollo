/**
 * @file tests/unit/test_announce_validation.cpp
 * @brief Validation of ANNOUNCE audio parameters.
 */
#include "../tests_common.h"

#include <src/audio.h>

TEST(AnnounceValidationTest, AcceptsSupportedAudioDurations) {
  for (int duration : {2, 5, 10, 20, 40, 60}) {
    EXPECT_TRUE(audio::valid_packet_duration(duration)) << duration;
  }
  for (int duration : {-20, 0, 1, 3, 4, 15, 30, 61, 1000}) {
    EXPECT_FALSE(audio::valid_packet_duration(duration)) << duration;
  }
}

TEST(AnnounceValidationTest, AcceptsSupportedChannelCounts) {
  for (int channels : {2, 6, 8}) {
    EXPECT_TRUE(audio::valid_channel_count(channels)) << channels;
  }
  for (int channels : {-2, 0, 1, 3, 4, 5, 7, 9, 16}) {
    EXPECT_FALSE(audio::valid_channel_count(channels)) << channels;
  }
}
