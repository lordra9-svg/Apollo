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
  /// @details Only an opt-in heuristic. A frontbuffer-rendered plane updates pixels in
  ///          place without changing fb_id, so identity is not proof of unchanged content;
  ///          vrr_frame_dedupe is therefore off by default until a damage or flip signal
  ///          is available.
  class dedupe_t {
  public:
    enum class decision_e { capture, hold };
    static constexpr auto max_hold = std::chrono::milliseconds {50};

    /// Whether a capture at this key would duplicate the last one. Leaves the state alone,
    /// so a caller commits only after the frame was actually acquired.
    decision_e check(std::uint32_t fb_id, std::uint32_t cursor_fb_id, std::int32_t cursor_x, std::int32_t cursor_y, std::chrono::steady_clock::time_point now) const {
      const bool changed = fb_id != last_fb_id_ || cursor_fb_id != last_cursor_fb_id_ ||
                           cursor_x != last_cursor_x_ || cursor_y != last_cursor_y_;
      if (!changed && now - last_change_ < max_hold) {
        return decision_e::hold;
      }
      return decision_e::capture;
    }

    /// Record that the frame at this key was acquired.
    void commit(std::uint32_t fb_id, std::uint32_t cursor_fb_id, std::int32_t cursor_x, std::int32_t cursor_y, std::chrono::steady_clock::time_point now) {
      last_fb_id_ = fb_id;
      last_cursor_fb_id_ = cursor_fb_id;
      last_cursor_x_ = cursor_x;
      last_cursor_y_ = cursor_y;
      last_change_ = now;
      ++captures_;
    }

    decision_e observe(std::uint32_t fb_id, std::uint32_t cursor_fb_id, std::int32_t cursor_x, std::int32_t cursor_y, std::chrono::steady_clock::time_point now) {
      if (check(fb_id, cursor_fb_id, cursor_x, cursor_y, now) == decision_e::hold) {
        ++holds_;
        return decision_e::hold;
      }
      commit(fb_id, cursor_fb_id, cursor_x, cursor_y, now);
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
