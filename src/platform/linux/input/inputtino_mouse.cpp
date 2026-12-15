/**
 * @file src/platform/linux/input/inputtino_mouse.cpp
 * @brief Definitions for inputtino mouse input handling.
 */
// lib includes
#include <boost/locale.hpp>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "inputtino_common.h"
#include "inputtino_mouse.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::mouse {

  // Select inputtino's relative or absolute mouse device without moving the
  // pointer: replaying the last absolute position or a zero relative delta
  // only switches the active device (used to release a button on the device
  // that received its press).
  static void select_device(input_raw_t *raw, bool absolute) {
    if (!raw->mouse || raw->mouse_absolute == absolute) {
      return;
    }
    if (absolute) {
      (*raw->mouse).move_abs(raw->mouse_abs_x, raw->mouse_abs_y, raw->mouse_abs_width, raw->mouse_abs_height);
    } else {
      (*raw->mouse).move(0, 0);
    }
    raw->mouse_absolute = absolute;
  }

  void move(input_raw_t *raw, int deltaX, int deltaY) {
    if (raw->mouse) {
      (*raw->mouse).move(deltaX, deltaY);
      raw->mouse_absolute = false;
      raw->mouse_requested_absolute = false;
    }
  }

  void move_abs(input_raw_t *raw, const touch_port_t &touch_port, float x, float y) {
    if (raw->mouse) {
      // x/y are local to the streamed display in capture pixels. The absolute pointer
      // device spans the whole desktop in logical coordinates, so scale to the display's
      // logical space and apply its (rebased) origin before normalizing by the desktop span.
      const float desktop_x = x * touch_port.scale_x + touch_port.offset_x;
      const float desktop_y = y * touch_port.scale_y + touch_port.offset_y;
      (*raw->mouse).move_abs(desktop_x, desktop_y, touch_port.width, touch_port.height);
      raw->mouse_absolute = true;
      raw->mouse_requested_absolute = true;
      raw->mouse_abs_x = desktop_x;
      raw->mouse_abs_y = desktop_y;
      raw->mouse_abs_width = touch_port.width;
      raw->mouse_abs_height = touch_port.height;
    }
  }

  void button(input_raw_t *raw, int button, bool release) {
    if (raw->mouse) {
      inputtino::Mouse::MOUSE_BUTTON btn_type;
      switch (button) {
        case BUTTON_LEFT:
          btn_type = inputtino::Mouse::LEFT;
          break;
        case BUTTON_MIDDLE:
          btn_type = inputtino::Mouse::MIDDLE;
          break;
        case BUTTON_RIGHT:
          btn_type = inputtino::Mouse::RIGHT;
          break;
        case BUTTON_X1:
          btn_type = inputtino::Mouse::SIDE;
          break;
        case BUTTON_X2:
          btn_type = inputtino::Mouse::EXTRA;
          break;
        default:
          BOOST_LOG(warning) << "Unknown mouse button: " << button;
          return;
      }
      const bool tracked = button > 0 && button < static_cast<int>(raw->mouse_button_pressed.size());
      if (release) {
        if (tracked && raw->mouse_button_pressed[button]) {
          // Send the release to the device that received the press, even if
          // relative/absolute motion selected the other one in between.
          select_device(raw, raw->mouse_button_absolute[button]);
          (*raw->mouse).release(btn_type);
          raw->mouse_button_pressed[button] = false;
          select_device(raw, raw->mouse_requested_absolute);
        } else {
          select_device(raw, raw->mouse_requested_absolute);
          (*raw->mouse).release(btn_type);
        }
      } else {
        if (tracked && raw->mouse_button_pressed[button]) {
          // A delayed logical release may not have run yet. Release the previous
          // owner device first, then deliver the new press to the requested device.
          select_device(raw, raw->mouse_button_absolute[button]);
          (*raw->mouse).release(btn_type);
          raw->mouse_button_pressed[button] = false;
        }
        select_device(raw, raw->mouse_requested_absolute);
        (*raw->mouse).press(btn_type);
        if (tracked) {
          raw->mouse_button_pressed[button] = true;
          raw->mouse_button_absolute[button] = raw->mouse_requested_absolute;
        }
      }
    }
  }

  void scroll(input_raw_t *raw, int high_res_distance) {
    if (raw->mouse) {
      (*raw->mouse).vertical_scroll(high_res_distance);
    }
  }

  void hscroll(input_raw_t *raw, int high_res_distance) {
    if (raw->mouse) {
      (*raw->mouse).horizontal_scroll(high_res_distance);
    }
  }

  util::point_t get_location(input_raw_t *raw) {
    if (raw->mouse) {
      // TODO: decide what to do after https://github.com/games-on-whales/inputtino/issues/6 is resolved.
      // TODO: auto x = (*raw->mouse).get_absolute_x();
      // TODO: auto y = (*raw->mouse).get_absolute_y();
      return {0, 0};
    }
    return {0, 0};
  }
}  // namespace platf::mouse
