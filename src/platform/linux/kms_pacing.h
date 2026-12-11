/**
 * @file src/platform/linux/kms_pacing.h
 * @brief Present-paced KMS polling and cursor-aware frame dedupe.
 */
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace platf::kms {
  inline constexpr auto vrr_poll_interval = std::chrono::milliseconds{1};

  inline std::chrono::nanoseconds pacing_step(std::chrono::nanoseconds frame_delay, bool low_latency) {
    if (!low_latency) {
      return frame_delay;
    }
    return std::min(frame_delay, std::chrono::duration_cast<std::chrono::nanoseconds>(vrr_poll_interval));
  }

  /// Cursor-aware frame dedupe: hold an unchanged primary framebuffer for up to
  /// max_hold, but capture immediately when the framebuffer or cursor changes.
  class dedupe_t {
  public:
    enum class decision_e { capture, hold };
    static constexpr auto max_hold = std::chrono::milliseconds {50};

    decision_e observe(std::uint32_t fb_id, std::uint32_t cursor_fb_id, std::int32_t cursor_x, std::int32_t cursor_y, std::chrono::steady_clock::time_point now) {
      const bool changed = fb_id != last_fb_id_ || cursor_fb_id != last_cursor_fb_id_ ||
                           cursor_x != last_cursor_x_ || cursor_y != last_cursor_y_;
      if (!changed && now - last_change_ < max_hold) {
        ++holds_;
        return decision_e::hold;
      }
      last_fb_id_ = fb_id;
      last_cursor_fb_id_ = cursor_fb_id;
      last_cursor_x_ = cursor_x;
      last_cursor_y_ = cursor_y;
      last_change_ = now;
      ++captures_;
      return decision_e::capture;
    }

    std::uint64_t captures() const { return captures_; }
    std::uint64_t holds() const { return holds_; }

  private:
    std::uint32_t last_fb_id_ {0};
    std::uint32_t last_cursor_fb_id_ {0};
    std::int32_t last_cursor_x_ {0};
    std::int32_t last_cursor_y_ {0};
    std::chrono::steady_clock::time_point last_change_ {};
    std::uint64_t captures_ {0};
    std::uint64_t holds_ {0};
  };
}  // namespace platf::kms
