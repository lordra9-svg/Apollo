/**
 * @file src/input.h
 * @brief Declarations for gamepad, keyboard, and mouse input handling.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

// local includes
#include "platform/common.h"
#include "thread_safe.h"
#include "crypto.h"

namespace input {
  struct input_t;

  struct controller_transition_t {
    int controller_number {-1};
    bool attached {};
    std::uint64_t sequence {};
  };

  struct controller_projection_t {
    std::array<bool, platf::MAX_GAMEPADS> attached {};
    std::array<std::uint64_t, platf::MAX_GAMEPADS> latest_sequence {};
    std::uint64_t next_sequence {};
  };

  controller_transition_t admit_controller_transition(controller_projection_t &projection, int controller_number, bool attached);
  controller_transition_t replace_controller_transition(controller_transition_t existing, int controller_number, bool attached);
  void batch_controller_transition(controller_transition_t &dest, const controller_transition_t &src);
  void complete_controller_transition(controller_projection_t &projection, const controller_transition_t &transition, bool actual_attached);
  bool controller_packet_changes_hold(const controller_projection_t &projection, const std::vector<std::uint8_t> &input_data);

  struct controller_overflow_regression_result_t {
    bool queue_was_full {};
    bool arrival_failure_projected {};
    bool replacement_preserved_sequence {};
    bool batching_preserved_sequence {};
    bool allocation_failure_projected {};
    bool reconciliation_requested {};
    bool held_key_retained {};
    bool key_repeat_retained {};
    bool unsupported_controller_touch_pointer_dropped {};
    bool detach_rebuild_preserved_queued_controller_touch {};
    bool shortcut_key_drop_noop {};
    bool unsupported_controller_touch_event_dropped {};
    bool shortcut_consumed_not_modifier_hold {};
    bool shortcut_conditional_release_reconciles {};
    bool shortcut_consumed_conditional_cleared {};
    bool shortcut_conditional_ordinary_hold_projected {};
    bool unmapped_controller_touch_release_noop {};
    bool projected_controller_touch_release_reconciles {};
    bool pressure_driven_controller_touch_classified {};
  };

  /**
   * @brief Test seam exercising the controller lifecycle projection through the
   * full-queue drop path without constructing platform input state.
   */
  controller_overflow_regression_result_t run_controller_overflow_regression();

  struct touch_projection_regression_result_t {
    bool rejected_new_contact_removed {};
    bool accepted_contact_preserved_on_failed_move {};
    bool later_queued_down_preserved {};
    bool accepted_contacts_bounded {};
    bool backend_cancel_cleared_accepted {};
    bool backend_cancel_cleared_stale_projected {};
    bool backend_cancel_preserved_queued_transition {};
    bool failure_correction_projection_capped {};
    bool capped_accepted_move_noop {};
    bool unknown_touch_event_dropped {};
    bool invalid_pen_event_dropped {};
    bool invalid_controller_touch_event_dropped {};
    bool pen_up_buttons_preserved_for_recovery {};
    bool idle_cancel_noop {};
    bool unknown_touch_release_noop {};
    bool full_projection_touch_release_reconciles {};
    bool pen_hover_projection_matches_backend {};
    bool pen_hover_cancel_matches_backend {};
    bool pen_contact_cancel_recovery_preserved {};
    bool pen_button_cancel_recovery_preserved {};
    bool queued_touch_release_resolves_cancel {};
    bool queued_touch_release_resolves_pointer {};
    bool queued_pen_release_resolves_cancel {};
    bool failed_absent_pointer_release_not_terminal {};
    bool failed_accepted_pointer_release_terminal {};
    bool failed_cancel_all_terminal {};
  };

  touch_projection_regression_result_t run_touch_projection_regression();

  struct modifier_pending_regression_result_t {
    bool obsolete_pending_not_suppressing {};
    bool current_pending_suppressing {};
  };

  modifier_pending_regression_result_t run_modifier_pending_regression();

  void print(void *input);
  void reset(std::shared_ptr<input_t> &input);

  /**
   * @brief Validate an input packet's header, declared length, and type-specific minimum size.
   * @param input_data Raw input packet bytes.
   * @return True if the packet is well-formed and safe to cast to its typed struct.
   */
  bool valid_packet(const std::vector<std::uint8_t> &input_data);

  /**
   * @brief Whether a packet magic represents replaceable continuous motion.
   * @param magic Host-order input magic (little-endian decoded from the packet header).
   * @return True for packets whose older state may be dropped or coalesced under queue pressure.
   */
  bool is_replaceable_motion(std::uint32_t magic);

  /**
   * @brief Whether an incoming controller state may replace a queued packet.
   * @details Replacement is only allowed for a compatible state report for the
   *          same controller so newer analog values cannot cross an intervening
   *          input packet and reorder host-visible events.
   * @param queued Raw queued input packet bytes.
   * @param incoming Raw incoming controller-state packet bytes.
   * @return True if `incoming` may replace `queued` in place.
   */
  bool can_replace_controller_state(const std::vector<std::uint8_t> &queued, const std::vector<std::uint8_t> &incoming);

  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, const crypto::PERM& permission);

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init();

  bool probe_gamepads();

  std::shared_ptr<input_t> alloc(safe::mail_t mail);

  /**
   * @brief Placement of the host display's image inside the client stream.
   *
   * The encoder aspect-fits the host display into the client stream (config.width x config.height),
   * adding letterbox/pillarbox bars when the aspect ratios differ. All values are in client stream pixels,
   * except the scale ratios which convert stream pixels into host display pixels.
   */
  struct touch_scale_t {
    float scale_x, scale_y;  ///< Host display pixels per client stream pixel (display size / video content size).
    float content_x, content_y;  ///< Top-left corner of the video content inside the stream.
    float content_width, content_height;  ///< Size of the video content inside the stream.
  };

  /**
   * @brief Compute the aspect-fit placement and scale ratios of a host display inside a client stream.
   * @param stream_width Width of the client stream (config.width).
   * @param stream_height Height of the client stream (config.height).
   * @param display_width Width of the captured host display.
   * @param display_height Height of the captured host display.
   * @return The scale ratios and active video area. Returns an identity mapping for invalid sizes.
   */
  touch_scale_t compute_touch_scale(int stream_width, int stream_height, int display_width, int display_height);

  struct touch_port_t: public platf::touch_port_t {
    // offset_x/offset_y: position of the captured display in the host environment (virtual desktop)
    // width/height: size of the client stream

    // Size of the whole host environment (virtual desktop)
    int env_width, env_height;

    // Size of the captured host display
    int display_width, display_height;

    // Mapping from client stream pixels to host display pixels
    touch_scale_t scale;

    explicit operator bool() const {
      return width > 0 && height > 0 && env_width > 0 && env_height > 0 && display_width > 0 && display_height > 0;
    }
  };

  /**
   * @brief Build the touch port for a captured display and a client stream size.
   */
  touch_port_t make_touch_port(int offset_x, int offset_y, int stream_width, int stream_height, int display_width, int display_height, int env_width, int env_height, int virtual_x = 0, int virtual_y = 0, float scale_x = 1.0f, float scale_y = 1.0f);

  /**
   * @brief Map normalized client coordinates to display-local host pixels.
   *
   * The client reports positions normalized (0..1) against its whole stream surface, letterbox bars included.
   * Positions are clamped to the active video area, then scaled by the per-axis ratios of `port.scale`,
   * so (0,0) maps to (0,0) and (1,1) maps to (display_width, display_height) when there are no bars.
   *
   * @param port The touch port.
   * @param x Normalized client X coordinate (0..1).
   * @param y Normalized client Y coordinate (0..1).
   * @return Display-local host pixel coordinates in [0, display_width] x [0, display_height].
   */
  std::pair<float, float> client_to_display(const touch_port_t &port, float x, float y);

  /**
   * @brief Scale of a normalized client contact area into host display pixels, per axis.
   *
   * Contact areas are normalized against the client stream surface, so one unit on each axis
   * equals the stream size times the stream-to-display scale ratio of that axis.
   */
  std::pair<float, float> client_contact_area_scalar(const touch_port_t &port);

  /**
   * @brief The port handed to platf::abs_mouse().
   *
   * It is {offset_x, offset_y, env_width, env_height}: the display offset inside the host
   * environment and the size of the whole environment. abs_mouse() receives display-local host pixels.
   */
  platf::touch_port_t platform_touch_port(const touch_port_t &port);

  /**
   * @brief The port handed to platf::touch_update()/pen_update().
   *
   * Platform contract (relied on by the Windows and Linux backends):
   *  - the port is {offset_x, offset_y, display_width, display_height}: the streamed display's
   *    offset inside the host environment and its size in host pixels;
   *  - touch.x/pen.x = display-local host pixel / display_width, touch.y/pen.y = display-local host pixel / display_height,
   *    i.e. normalized against the streamed display, so host pixel = x * port.width + port.offset_x;
   *  - contactAreaMajor/Minor are in host pixels (see client_contact_area_scalar()).
   *
   * Compositors bind an absolute touch/pen device to a single output, so normalizing against
   * the streamed display (not the whole environment) keeps touches on that display.
   */
  platf::touch_port_t platform_display_port(const touch_port_t &port);

  /**
   * @brief Scale the ellipse axes according to the provided size.
   * @param val The major and minor axis pair.
   * @param rotation The rotation value from the touch/pen event.
   * @param scalar The scalar cartesian coordinate pair.
   * @return The major and minor axis pair.
   */
  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar);
}  // namespace input
