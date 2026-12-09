/**
 * @file src/platform/linux/kms_pacing.h
 * @brief Present-paced KMS polling.
 *
 * Legacy KMS capture sleeps for the whole stream frame period, so a new game frame
 * waits up to one full period before it is picked up. With vrr_low_latency the
 * capture loop polls at 1 ms and only delivers when it sees a new frame, so the
 * capture age drops towards the poll interval instead of the frame period.
 */
#pragma once

#include <algorithm>
#include <chrono>

namespace platf::kms {
  inline constexpr auto vrr_poll_interval = std::chrono::milliseconds{1};

  inline std::chrono::nanoseconds pacing_step(std::chrono::nanoseconds frame_delay, bool low_latency) {
    if (!low_latency) {
      return frame_delay;
    }
    return std::min(frame_delay, std::chrono::duration_cast<std::chrono::nanoseconds>(vrr_poll_interval));
  }
}  // namespace platf::kms
