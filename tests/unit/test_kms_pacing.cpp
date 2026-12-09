// SPDX-License-Identifier: GPL-3.0-or-later
// KMS present-paced polling: before/after capture age on a synthetic source.

#include "src/platform/linux/kms_pacing.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <optional>

namespace {
struct sim_t {
  double mean_age_ms;
  int deliveries;
};

sim_t simulate(std::chrono::nanoseconds poll, std::chrono::nanoseconds source, std::chrono::nanoseconds duration) {
  std::optional<std::chrono::nanoseconds> last_frame;
  std::chrono::nanoseconds last_delivered {-1};
  auto next_source = source;
  int deliveries = 0;
  double total_age = 0;

  for (auto now = std::chrono::nanoseconds {0}; now < duration; now += poll) {
    while (next_source <= now) {
      last_frame = next_source;
      next_source += source;
    }
    if (last_frame && *last_frame != last_delivered) {
      ++deliveries;
      total_age += std::chrono::duration<double, std::milli>(now - *last_frame).count();
      last_delivered = *last_frame;
    }
  }
  return {deliveries ? total_age / deliveries : 0, deliveries};
}
}  // namespace

TEST(KmsPacing, PollingStep) {
  const auto delay = std::chrono::nanoseconds {16'666'667};
  EXPECT_EQ(platf::kms::pacing_step(delay, false), delay);
  EXPECT_EQ(platf::kms::pacing_step(delay, true), std::chrono::milliseconds {1});
}

TEST(KmsPacing, PresentPacedPollingReducesCaptureAge) {
  const auto source = std::chrono::nanoseconds {9'615'385};  // 104 fps
  const auto legacy = simulate(std::chrono::nanoseconds {16'666'667}, source, std::chrono::seconds {1});
  const auto paced = simulate(std::chrono::milliseconds {1}, source, std::chrono::seconds {1});

  std::printf("legacy mean capture age %.2f ms, paced %.2f ms\n", legacy.mean_age_ms, paced.mean_age_ms);
  EXPECT_LT(paced.mean_age_ms, legacy.mean_age_ms);
  EXPECT_LT(paced.mean_age_ms, 2.0);
  EXPECT_GT(legacy.mean_age_ms, 5.0);
}
