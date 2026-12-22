/**
 * @file src/platform/linux/input/inputtino_touch.cpp
 * @brief Definitions for inputtino touch input handling.
 */
// lib includes
#include <boost/locale.hpp>
#include <inputtino/input.hpp>
#include <libevdev/libevdev.h>

// local includes
#include "inputtino_common.h"
#include "inputtino_touch.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"

using namespace std::literals;

namespace platf::touch {
  // inputtino's touchscreen advertises 16 multi-touch slots.
  static constexpr std::size_t MAX_TOUCH_FINGERS = 16;

  bool update(client_input_raw_t *raw, const touch_port_t &touch_port, const touch_input_t &touch, bool *cancelled_all) {
    if (cancelled_all) {
      *cancelled_all = false;
    }
    if (!raw->touch) {
      if (touch.eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
        if (cancelled_all) {
          *cancelled_all = true;
        }
        return true;
      }
      return false;
    }
    {
      switch (touch.eventType) {
        case LI_TOUCH_EVENT_HOVER:
        case LI_TOUCH_EVENT_DOWN:
        case LI_TOUCH_EVENT_MOVE:
          {
            // Reject new contacts once every slot is occupied: inputtino's
            // slot allocator must not retain IDs beyond its advertised slots.
            if (raw->active_fingers.find(touch.pointerId) == raw->active_fingers.end() &&
                raw->active_fingers.size() >= MAX_TOUCH_FINGERS) {
              BOOST_LOG(verbose) << "Ignoring touch pointer "sv << touch.pointerId << ": all "sv << MAX_TOUCH_FINGERS << " slots are in use"sv;
              return false;
            }
            // Convert our 0..360 range to -90..90 relative to Y axis
            int adjusted_angle = touch.rotation;

            if (adjusted_angle > 90 && adjusted_angle < 270) {
              // Lower hemisphere
              adjusted_angle = 180 - adjusted_angle;
            }

            // Wrap the value if it's out of range
            if (adjusted_angle > 90) {
              adjusted_angle -= 360;
            } else if (adjusted_angle < -90) {
              adjusted_angle += 360;
            }
            auto x = to_desktop_fraction(touch.x, touch_port, true);
            auto y = to_desktop_fraction(touch.y, touch_port, false);
            (*raw->touch).place_finger(touch.pointerId, x, y, touch.pressureOrDistance, adjusted_angle);
            raw->active_fingers.insert(touch.pointerId);
            break;
          }
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
          {
            (*raw->touch).release_finger(touch.pointerId);
            raw->active_fingers.erase(touch.pointerId);
            break;
          }
        case LI_TOUCH_EVENT_CANCEL_ALL:
          {
            for (auto pointer_id : raw->active_fingers) {
              (*raw->touch).release_finger(pointer_id);
            }
            raw->active_fingers.clear();
            if (cancelled_all) {
              *cancelled_all = true;
            }
            break;
          }
      }
    }
    return true;
  }
}  // namespace platf::touch
