/**
 * @file src/platform/linux/input/inputtino.cpp
 * @brief Definitions for the inputtino Linux input handling.
 */
// lib includes
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "inputtino_common.h"
#include "inputtino_gamepad.h"
#include "inputtino_keyboard.h"
#include "inputtino_mouse.h"
#include "inputtino_pen.h"
#include "inputtino_touch.h"
#include "src/config.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf {

  input_t input() {
    return {new input_raw_t()};
  }

  std::unique_ptr<client_input_t> allocate_client_input_context(input_t &input) {
    return std::make_unique<client_input_raw_t>(input);
  }

  void freeInput(void *p) {
    auto *input = (input_raw_t *) p;
    delete input;
  }

  bool move_mouse(input_t &input, int deltaX, int deltaY, std::uint64_t /*expected_desktop*/) {
    auto raw = (input_raw_t *) input.get();
    if (!raw->mouse) {
      return false;
    }
    platf::mouse::move(raw, deltaX, deltaY);
    return true;
  }

  bool abs_mouse(input_t &input, const touch_port_t &touch_port, float x, float y, std::uint64_t /*expected_desktop*/) {
    auto raw = (input_raw_t *) input.get();
    if (!raw->mouse) {
      return false;
    }
    platf::mouse::move_abs(raw, touch_port, x, y);
    return true;
  }

  bool button_mouse(input_t &input, int button, bool release, std::uint64_t /*expected_desktop*/, std::uint64_t *used_desktop) {
    if (used_desktop) {
      *used_desktop = 0;
    }
    auto raw = (input_raw_t *) input.get();
    if (!raw->mouse) {
      return false;
    }
    platf::mouse::button(raw, button, release);
    return true;
  }

  bool mouse_button_supported(int button) {
    return button >= 1 && button <= 5;
  }

  void scroll(input_t &input, int high_res_distance) {
    auto raw = (input_raw_t *) input.get();
    platf::mouse::scroll(raw, high_res_distance);
  }

  void hscroll(input_t &input, int high_res_distance) {
    auto raw = (input_raw_t *) input.get();
    platf::mouse::hscroll(raw, high_res_distance);
  }

  namespace {
    /**
     * @brief Normalize generic modifier VKEYs to the key inputtino tracks for them.
     * @details inputtino maps generic Shift/Ctrl/Alt and their left variants to the
     *          same Linux key, so press/release and ownership identity must agree.
     */
    uint16_t canonical_keyboard_key(uint16_t modcode) {
      switch (modcode) {
        case 0x10:  // VK_SHIFT -> VK_LSHIFT
          return 0xA0;
        case 0x11:  // VK_CONTROL -> VK_LCONTROL
          return 0xA2;
        case 0x12:  // VK_MENU -> VK_LMENU
          return 0xA4;
        default:
          return modcode;
      }
    }
  }  // namespace

  bool keyboard_update(input_t &input, uint16_t modcode, bool release, uint8_t flags, std::uint64_t /*expected_desktop*/, std::uint64_t *used_desktop) {
    if (used_desktop) {
      *used_desktop = 0;
    }
    auto raw = (input_raw_t *) input.get();
    if (!raw->keyboard) {
      return false;
    }
    platf::keyboard::update(raw, canonical_keyboard_key(modcode), release, flags);
    return true;
  }

  std::optional<uint16_t> keyboard_key_identity(uint16_t modcode, uint8_t flags) {
    (void) flags;
    const auto canonical = canonical_keyboard_key(modcode);
    if (!platf::keyboard::key_supported(canonical)) {
      return std::nullopt;
    }
    return canonical;
  }

  uint8_t keyboard_ownership_flags(uint16_t modcode, uint8_t flags) {
    (void) modcode;
    (void) flags;
    return 0;
  }

  void unicode(input_t &input, char *utf8, int size) {
    auto raw = (input_raw_t *) input.get();
    platf::keyboard::unicode(raw, utf8, size);
  }

  bool touch_update(client_input_t *input, const touch_port_t &touch_port, const touch_input_t &touch, bool *cancelled_all) {
    auto raw = (client_input_raw_t *) input;
    return platf::touch::update(raw, touch_port, touch, cancelled_all);
  }

  bool pen_update(client_input_t *input, const touch_port_t &touch_port, const pen_input_t &pen, bool *completed_cancellation, bool *attempted_contact_release) {
    if (completed_cancellation) {
      *completed_cancellation = false;
    }
    if (attempted_contact_release) {
      *attempted_contact_release = false;
    }
    auto raw = (client_input_raw_t *) input;
    return platf::pen::update(raw, touch_port, pen);
  }

  int alloc_gamepad(input_t &input, const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue) {
    auto raw = (input_raw_t *) input.get();
    return platf::gamepad::alloc(raw, id, metadata, feedback_queue);
  }

  void free_gamepad(input_t &input, int nr) {
    auto raw = (input_raw_t *) input.get();
    platf::gamepad::free(raw, nr);
  }

  void gamepad_update(input_t &input, int nr, const gamepad_state_t &gamepad_state) {
    auto raw = (input_raw_t *) input.get();
    platf::gamepad::update(raw, nr, gamepad_state);
  }

  bool pen_buttons_equal(std::uint8_t a, std::uint8_t b) {
    constexpr std::uint8_t supported = LI_PEN_BUTTON_PRIMARY | LI_PEN_BUTTON_SECONDARY | LI_PEN_BUTTON_TERTIARY;
    return (a & supported) == (b & supported);
  }

  bool pen_button_released(std::uint8_t previous, std::uint8_t current) {
    constexpr std::uint8_t supported = LI_PEN_BUTTON_PRIMARY | LI_PEN_BUTTON_SECONDARY | LI_PEN_BUTTON_TERTIARY;
    return ((previous & supported) & static_cast<std::uint8_t>(~current)) != 0;
  }

  bool pen_event_retains_contact(std::uint8_t event_type) {
    return event_type == LI_TOUCH_EVENT_DOWN || event_type == LI_TOUCH_EVENT_MOVE;
  }

  bool controller_touch_supported(input_t &input, int global_index) {
    auto raw = (input_raw_t *) input.get();
    if (!raw || global_index < 0 || static_cast<std::size_t>(global_index) >= raw->gamepads.size()) {
      return false;
    }
    const auto &gamepad = raw->gamepads[global_index];
    return gamepad && gamepad->joypad &&
           std::holds_alternative<inputtino::PS5Joypad>(*gamepad->joypad);
  }

  std::int64_t controller_touch_max_pointer(input_t &input, int global_index) {
    return controller_touch_supported(input, global_index) ? 1 : -1;
  }

  std::uint32_t controller_touch_event_mask(input_t &input, int global_index) {
    if (!controller_touch_supported(input, global_index)) {
      return 0;
    }
    return (1u << LI_TOUCH_EVENT_HOVER) |
           (1u << LI_TOUCH_EVENT_DOWN) |
           (1u << LI_TOUCH_EVENT_UP) |
           (1u << LI_TOUCH_EVENT_MOVE) |
           (1u << LI_TOUCH_EVENT_CANCEL) |
           (1u << LI_TOUCH_EVENT_BUTTON_ONLY) |
           (1u << LI_TOUCH_EVENT_HOVER_LEAVE) |
           (1u << LI_TOUCH_EVENT_CANCEL_ALL);
  }

  bool controller_touch_uses_pressure(input_t &input, int global_index) {
    return controller_touch_supported(input, global_index);
  }

  void gamepad_touch(input_t &input, const gamepad_touch_t &touch) {
    auto raw = (input_raw_t *) input.get();
    platf::gamepad::touch(raw, touch);
  }

  void gamepad_motion(input_t &input, const gamepad_motion_t &motion) {
    auto raw = (input_raw_t *) input.get();
    platf::gamepad::motion(raw, motion);
  }

  void gamepad_battery(input_t &input, const gamepad_battery_t &battery) {
    auto raw = (input_raw_t *) input.get();
    platf::gamepad::battery(raw, battery);
  }

  platform_caps::caps_t get_capabilities() {
    platform_caps::caps_t caps = 0;
    // TODO: if has_uinput
    caps |= platform_caps::pen_touch;

    // We support controller touchpad input only when emulating the PS5 controller
    if (config::input.gamepad == "ds5"sv || config::input.gamepad == "auto"sv) {
      caps |= platform_caps::controller_touch;
    }

    return caps;
  }

  util::point_t get_mouse_loc(input_t &input) {
    auto raw = (input_raw_t *) input.get();
    return platf::mouse::get_location(raw);
  }

  std::vector<supported_gamepad_t> &supported_gamepads(input_t *input) {
    return platf::gamepad::supported_gamepads(input);
  }
}  // namespace platf
