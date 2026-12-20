/**
 * @file src/platform/linux/input/inputtino_common.h
 * @brief Declarations for inputtino common input handling.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <set>

// lib includes
#include <algorithm>
#include <boost/locale.hpp>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf {

  using joypads_t = std::variant<inputtino::XboxOneJoypad, inputtino::SwitchJoypad, inputtino::PS5Joypad>;

  struct joypad_state {
    std::unique_ptr<joypads_t> joypad;
    gamepad_feedback_msg_t last_rumble;
    gamepad_feedback_msg_t last_rgb_led;
    std::set<std::uint32_t> active_touch_pointers;
  };

  struct input_raw_t {
    input_raw_t():
        mouse(inputtino::Mouse::create({
          .name = "Mouse passthrough",
          .vendor_id = 0xBEEF,
          .product_id = 0xDEAD,
          .version = 0x111,
        })),
        keyboard(inputtino::Keyboard::create({
          .name = "Keyboard passthrough",
          .vendor_id = 0xBEEF,
          .product_id = 0xDEAD,
          .version = 0x111,
        })),
        gamepads(MAX_GAMEPADS) {
      if (!mouse) {
        BOOST_LOG(warning) << "Unable to create virtual mouse: " << mouse.getErrorMessage();
      }
      if (!keyboard) {
        BOOST_LOG(warning) << "Unable to create virtual keyboard: " << keyboard.getErrorMessage();
      }
    }

    ~input_raw_t() = default;

    // All devices are wrapped in Result because it might be that we aren't able to create them (ex: udev permission denied)
    inputtino::Result<inputtino::Mouse> mouse;
    inputtino::Result<inputtino::Keyboard> keyboard;
    /// Canonical key codes currently held through keyboard_update().
    std::set<std::uint16_t> keyboard_pressed_keys;

    /**
     * A list of gamepads that are currently connected.
     * The pointer is shared because that state will be shared with background threads that deal with rumble and LED
     */
    std::vector<std::shared_ptr<joypad_state>> gamepads;

    /// Which inputtino mouse device is currently active: the last real motion
    /// selected it (false = relative, true = absolute). Mirrors inputtino's
    /// internal flag so button releases can be routed to the press device.
    bool mouse_absolute {false};
    /// Motion mode requested by the last real movement (restored after a
    /// release temporarily switches devices).
    bool mouse_requested_absolute {false};
    /// Last absolute coordinates, replayable to re-select the absolute device
    /// at the same pointer position without moving it.
    float mouse_abs_x {0.0f};
    float mouse_abs_y {0.0f};
    int mouse_abs_width {1};
    int mouse_abs_height {1};
    /// Per Moonlight button id (1..5): whether pressed and on which device.
    std::array<bool, 6> mouse_button_pressed {};
    std::array<bool, 6> mouse_button_absolute {};
  };

  struct client_input_raw_t: public client_input_t {
    client_input_raw_t(input_t &input):
        touch(inputtino::TouchScreen::create({
          .name = "Touch passthrough",
          .vendor_id = 0xBEEF,
          .product_id = 0xDEAD,
          .version = 0x111,
        })),
        pen(inputtino::PenTablet::create({
          .name = "Pen passthrough",
          .vendor_id = 0xBEEF,
          .product_id = 0xDEAD,
          .version = 0x111,
        })) {
      global = (input_raw_t *) input.get();
      if (!touch) {
        BOOST_LOG(warning) << "Unable to create virtual touch screen: " << touch.getErrorMessage();
      }
      if (!pen) {
        BOOST_LOG(warning) << "Unable to create virtual pen tablet: " << pen.getErrorMessage();
      }
    }

    input_raw_t *global;

    // Device state and handles for pen and touch input must be stored in the per-client
    // input context, because each connected client may be sending their own independent
    // pen/touch events. To maintain separation, we expose separate pen and touch devices
    // for each client.
    inputtino::Result<inputtino::TouchScreen> touch;
    inputtino::Result<inputtino::PenTablet> pen;

    // Pointer IDs of the fingers currently placed on the touch screen, so they can all be
    // released on LI_TOUCH_EVENT_CANCEL_ALL.
    std::set<std::uint32_t> active_fingers;

    // Last submitted pen state in desktop-normalized coordinates, used to lift an
    // active contact at its current location on LI_TOUCH_EVENT_CANCEL_ALL.
    bool pen_has_state {false};
    bool pen_in_contact {false};
    std::uint8_t pen_buttons {0};
    float pen_last_x {0.0f};
    float pen_last_y {0.0f};
    float pen_last_tilt_x {0.0f};
    float pen_last_tilt_y {0.0f};
  };

  /**
   * @brief Clamp a coordinate normalized against the streamed display.
   * @details The compositor binds the absolute touch/pen device to a single output, so the
   *          coordinate is relative to that output and must not include the display offset.
   */
  inline float to_display(float value) {
    return std::clamp(value, 0.0f, 1.0f);
  }

  /// Convert a display-local fraction into a fraction of the whole logical
  /// desktop (needed for unbound Linux uinput touch/pen devices).
  inline float to_desktop_fraction(float value, const touch_port_t &port, bool horizontal) {
    const int local_span = horizontal ? port.width : port.height;
    const int offset = horizontal ? port.offset_x : port.offset_y;
    const float scale = horizontal ? port.scale_x : port.scale_y;
    const int desktop_span = horizontal ? port.desktop_width : port.desktop_height;
    if (desktop_span <= 0) {
      return std::clamp(value, 0.0f, 1.0f);
    }
    return std::clamp((value * static_cast<float>(local_span) * scale + static_cast<float>(offset)) /
                        static_cast<float>(desktop_span),
                      0.0f, 1.0f);
  }

  inline float deg2rad(float degree) {
    return degree * (M_PI / 180.f);
  }
}  // namespace platf
