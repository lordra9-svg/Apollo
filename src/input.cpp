/**
 * @file src/input.cpp
 * @brief Definitions for gamepad, keyboard, and mouse input handling.
 */
#include <cstdint>
extern "C" {
#include <moonlight-common-c/src/Input.h>
#include <moonlight-common-c/src/Limelight.h>
}

// standard includes
#include <algorithm>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstring>
#include <list>
#include <map>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// lib includes
#include <boost/endian/buffers.hpp>

// local includes
#include "config.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "platform/common.h"
#include "thread_pool.h"
#include "utility.h"

// Win32 WHEEL_DELTA constant
#ifndef WHEEL_DELTA
  #define WHEEL_DELTA 120
#endif

using namespace std::literals;

namespace input {

  constexpr auto MAX_GAMEPADS = std::min((std::size_t) platf::MAX_GAMEPADS, sizeof(std::int16_t) * 8);
#define DISABLE_LEFT_BUTTON_DELAY ((thread_pool_util::ThreadPool::task_id_t) 0x01)
#define ENABLE_LEFT_BUTTON_DELAY ((thread_pool_util::ThreadPool::task_id_t) 0x00)

  /// Maximum number of input packets waiting for the input thread pool.
  constexpr std::size_t MAX_INPUT_QUEUE_DEPTH = 1024;
  /// Maximum queue entries inspected while batching one input packet.
  constexpr std::size_t INPUT_BATCH_SCAN_LIMIT = 64;
  /// Maximum adjacent motion pairs inspected during one overflow compaction.
  constexpr std::size_t INPUT_COMPACT_SCAN_LIMIT = 64;
  /// Maximum controller lifecycle passes executed by one input worker task.
  constexpr std::size_t RECONCILE_LIFECYCLE_PASS_LIMIT = 4;
  /// Maximum pending key releases attempted by one retry task.
  constexpr std::size_t RELEASE_RETRY_BATCH_LIMIT = 32;
  /// Report dropped inputs on the first drop and then periodically.
  constexpr std::size_t DROPPED_INPUT_REPORT_INTERVAL = 1000;
  /// Maximum projected active touch contacts retained for overflow classification.
  constexpr std::size_t MAX_PROJECTED_TOUCH_CONTACTS = 64;
  /// Maximum accepted backend touch contacts retained for delivery-failure sync.
  constexpr std::size_t MAX_ACCEPTED_TOUCH_CONTACTS = 64;
  /// Maximum projected active controller-touch contacts retained for classification.
  constexpr std::size_t MAX_PROJECTED_CONTROLLER_TOUCH_CONTACTS = 64;

  constexpr auto VKEY_SHIFT = 0x10;
  constexpr auto VKEY_LSHIFT = 0xA0;
  constexpr auto VKEY_RSHIFT = 0xA1;
  constexpr auto VKEY_CONTROL = 0x11;
  constexpr auto VKEY_LCONTROL = 0xA2;
  constexpr auto VKEY_RCONTROL = 0xA3;
  constexpr auto VKEY_MENU = 0x12;
  constexpr auto VKEY_LMENU = 0xA4;
  constexpr auto VKEY_RMENU = 0xA5;

  enum class button_state_e {
    NONE,  ///< No button state
    DOWN,  ///< Button is down
    UP  ///< Button is up
  };

  template<std::size_t N>
  int alloc_id(std::bitset<N> &gamepad_mask) {
    for (int x = 0; x < gamepad_mask.size(); ++x) {
      if (!gamepad_mask[x]) {
        gamepad_mask[x] = true;
        return x;
      }
    }

    return -1;
  }

  template<std::size_t N>
  void free_id(std::bitset<N> &gamepad_mask, int id) {
    gamepad_mask[id] = false;
  }

  typedef uint32_t key_press_id_t;

  struct key_hold_t {
    key_press_id_t host_kpid {};
    key_press_id_t backend_kpid {};
    std::uint64_t desktop_identity {};
  };

  struct pending_key_release_t {
    key_press_id_t host_kpid {};
    key_press_id_t backend_kpid {};
    std::uint64_t epoch {};
    std::uint64_t desktop_identity {};
    bool attempted {};
  };

  struct key_press_state_t {
    std::size_t active_count {};
    std::size_t pending_release_count {};
    std::uint64_t release_epoch {};
    std::uint64_t desktop_identity {};
    std::unordered_map<std::uint64_t, std::size_t> desktop_active_counts;
    std::unordered_map<std::uint64_t, std::size_t> desktop_pending_counts;
    std::unordered_map<std::uint64_t, std::size_t> desktop_effective_pending_counts;
    std::unordered_map<std::uint64_t, std::uint64_t> desktop_release_epochs;
  };

  struct mouse_button_state_t {
    std::size_t active_count {};
    std::size_t pending_release_count {};
    std::uint64_t release_epoch {};
    std::uint64_t desktop_identity {};
    std::unordered_map<std::uint64_t, std::size_t> desktop_active_counts;
    std::unordered_map<std::uint64_t, std::uint64_t> desktop_release_epochs;
  };

  struct pending_button_release_t {
    std::uint64_t desktop_identity {};
    std::uint64_t epoch {};
    bool attempted {};
  };

  std::size_t desktop_active_count(const std::unordered_map<std::uint64_t, std::size_t> &counts, std::uint64_t desktop) {
    auto it = counts.find(desktop);
    return it == counts.end() ? 0 : it->second;
  }

  void increment_desktop_active(std::unordered_map<std::uint64_t, std::size_t> &counts, std::uint64_t desktop) {
    ++counts[desktop];
  }

  void decrement_desktop_active(std::unordered_map<std::uint64_t, std::size_t> &counts, std::uint64_t desktop) {
    auto it = counts.find(desktop);
    if (it == counts.end()) {
      return;
    }
    if (it->second > 1) {
      --it->second;
    } else {
      counts.erase(it);
    }
  }

  static std::uint64_t mouse_release_epoch_counter {};
  static std::uint64_t key_release_epoch_counter {};

  std::uint64_t mouse_epoch_for(const mouse_button_state_t &state, std::uint64_t desktop) {
    auto it = state.desktop_release_epochs.find(desktop);
    return it == state.desktop_release_epochs.end() ? 0 : it->second;
  }

  std::uint64_t bump_mouse_epoch(mouse_button_state_t &state, std::uint64_t desktop) {
    const auto epoch = ++mouse_release_epoch_counter;
    state.desktop_release_epochs[desktop] = epoch;
    state.release_epoch = epoch;
    state.desktop_identity = desktop;
    return epoch;
  }

  std::pair<std::size_t, std::uint64_t> button_release_key(std::size_t button, std::uint64_t desktop) {
    return {button, desktop};
  }

  void increment_desktop_pending(std::unordered_map<std::uint64_t, std::size_t> &counts, std::uint64_t desktop) {
    ++counts[desktop];
  }

  void decrement_desktop_pending(std::unordered_map<std::uint64_t, std::size_t> &counts, std::uint64_t desktop) {
    auto it = counts.find(desktop);
    if (it == counts.end()) {
      return;
    }
    if (it->second > 1) {
      --it->second;
    } else {
      counts.erase(it);
    }
  }

  std::uint64_t key_epoch_for(const key_press_state_t &state, std::uint64_t desktop) {
    auto it = state.desktop_release_epochs.find(desktop);
    return it == state.desktop_release_epochs.end() ? 0 : it->second;
  }

  std::uint64_t bump_key_epoch(key_press_state_t &state, std::uint64_t desktop) {
    const auto epoch = ++key_release_epoch_counter;
    state.desktop_release_epochs[desktop] = epoch;
    // Existing pending records for this desktop now have obsolete epochs and
    // remain only for cleanup retries.
    state.desktop_effective_pending_counts.erase(desktop);
    state.release_epoch = epoch;
    state.desktop_identity = desktop;
    return epoch;
  }

  void add_key_pending_ownership(key_press_state_t &state, const pending_key_release_t &pending) {
    ++state.pending_release_count;
    increment_desktop_pending(state.desktop_pending_counts, pending.desktop_identity);
    if (pending.epoch == key_epoch_for(state, pending.desktop_identity)) {
      increment_desktop_pending(state.desktop_effective_pending_counts, pending.desktop_identity);
    }
  }

  void remove_key_pending_ownership(key_press_state_t &state, const pending_key_release_t &pending) {
    if (state.pending_release_count > 0) {
      --state.pending_release_count;
    }
    decrement_desktop_pending(state.desktop_pending_counts, pending.desktop_identity);
    if (pending.epoch == key_epoch_for(state, pending.desktop_identity)) {
      decrement_desktop_pending(state.desktop_effective_pending_counts, pending.desktop_identity);
    }
  }

  std::pair<key_press_id_t, std::uint64_t> key_release_key(key_press_id_t client_kpid, std::uint64_t desktop) {
    return {client_kpid, desktop};
  }

  key_press_id_t make_kpid(uint16_t vk, uint8_t flags) {
    return (key_press_id_t) vk << 8 | flags;
  }

  uint16_t vk_from_kpid(key_press_id_t kpid) {
    return kpid >> 8;
  }

  uint8_t flags_from_kpid(key_press_id_t kpid) {
    return kpid & 0xFF;
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float.
   * @param f Netfloat value.
   * @return The native endianness float value.
   */
  float from_netfloat(const netfloat f) {
    netfloat bytes {};
    std::memcpy(bytes, f, sizeof(bytes));
    return boost::endian::endian_load<float, sizeof(float), boost::endian::order::little>(bytes);
  }

  /**
   * @brief Convert a little-endian netfloat to a native endianness float and clamps it.
   * @param f Netfloat value.
   * @param min The minimum value for clamping.
   * @param max The maximum value for clamping.
   * @return Clamped native endianness float value.
   */
  float from_clamped_netfloat(const netfloat f, float min, float max) {
    return std::clamp(from_netfloat(f), min, max);
  }

  static task_pool_util::TaskPool::task_id_t key_press_repeat_id {};
  static const input_t* key_press_repeat_owner {};
  static key_press_id_t key_press_repeat_client_kpid {};
  static std::uint8_t key_press_repeat_synthetic_modifiers {};
  static std::uint64_t key_press_repeat_generation {};
  static std::mutex key_press_mutex;
  static std::unordered_map<key_press_id_t, key_press_state_t> key_press {};
  static std::mutex mouse_press_mutex;
  // Indexed by Moonlight button id (BUTTON_LEFT = 1 .. BUTTON_X2 = 5); slot 0 is unused.
  static std::array<mouse_button_state_t, BUTTON_X2 + 1> mouse_press {};

  static platf::input_t platf_input;
  static std::bitset<platf::MAX_GAMEPADS> gamepadMask {};

  void free_gamepad(platf::input_t &platf_input, int id) {
    platf::gamepad_update(platf_input, id, platf::gamepad_state_t {});
    platf::free_gamepad(platf_input, id);

    free_id(gamepadMask, id);
  }

  struct gamepad_t {
    gamepad_t():
        gamepad_state {},
        back_timeout_id {},
        back_timeout_generation {},
        id {-1},
        back_button_state {button_state_e::NONE} {
    }

    ~gamepad_t() {
      if (back_timeout_id) {
        task_pool.cancel(back_timeout_id);
        back_timeout_id = 0;
      }
      ++back_timeout_generation;
      if (id >= 0) {
        task_pool.push([id = this->id]() {
          if (platf_input.get()) {
            free_gamepad(platf_input, id);
          } else {
            free_id(gamepadMask, id);
          }
        });
      }
    }

    platf::gamepad_state_t gamepad_state;

    thread_pool_util::ThreadPool::task_id_t back_timeout_id;
    std::uint64_t back_timeout_generation;

    int id;

    // When emulating the HOME button, we may need to artificially release the back button.
    // Afterwards, the gamepad state on sunshine won't match the state on Moonlight.
    // To prevent Sunshine from sending erroneous input data to the active application,
    // Sunshine forces the button to be in a specific state until the gamepad state matches that of
    // Moonlight once more.
    button_state_e back_button_state;
  };

  void cancel_back_timeout(gamepad_t &gamepad) {
    if (gamepad.back_timeout_id) {
      task_pool.cancel(gamepad.back_timeout_id);
      gamepad.back_timeout_id = 0;
    }
    ++gamepad.back_timeout_generation;
  }

  enum class hold_transition_e : std::uint8_t {
    NONE,
    KEY_DOWN,
    KEY_UP,
    BUTTON_DOWN,
    BUTTON_UP,
  };

  struct queued_input_t {
    std::vector<uint8_t> data;
    std::uint64_t pointer_motion_sequence {};
    std::uint64_t pointer_motion_dropped_before {};
    std::uint64_t pointer_motion_marker {};
    // Release/click metadata for synthetic timer ordering. Keeping it on the
    // queued entry means batching, replacement, erasure, and queue clears cannot
    // leave stale release state behind.
    key_press_id_t released_key_kpid {};
    bool has_released_key {};
    int released_back_controller {-1};
    bool right_button_down {};
    hold_transition_e hold_transition {hold_transition_e::NONE};
    key_press_id_t hold_key_kpid {};
    int hold_button {-1};
    std::uint64_t hold_transition_seq {};
    controller_transition_t controller_transition {};
  };

  struct pending_controller_t {
    bool detach {};
    bool attach {};
    bool has_arrival {};
    platf::gamepad_arrival_t arrival {};
  };

  struct input_t {
    enum shortkey_e {
      CTRL = 0x1,  ///< Control key
      ALT = 0x2,  ///< Alt key
      SHIFT = 0x4,  ///< Shift key
      SHORTCUT = CTRL | ALT | SHIFT  ///< Shortcut combination
    };

    input_t(
      safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event,
      platf::feedback_queue_t feedback_queue
    ):
        shortcutFlags {},
        gamepads(MAX_GAMEPADS),
        client_context {platf::allocate_client_input_context(platf_input)},
        platform_capabilities {platf::get_capabilities()},
        touch_port_event {std::move(touch_port_event)},
        feedback_queue {std::move(feedback_queue)},
        dropped_input_count {},
        drain_scheduled {},
        pointer_motion_stale {},
        reconcile_pending {},
        reconcile_after_drain {},
        mouse_left_button_timeout {},
        touch_port {},
        accumulated_vscroll_delta {},
        accumulated_hscroll_delta {} {
    }

    input_t():
        shortcutFlags {},
        gamepads(MAX_GAMEPADS),
        dropped_input_count {},
        drain_scheduled {},
        pointer_motion_stale {},
        reconcile_pending {},
        reconcile_after_drain {},
        mouse_left_button_timeout {},
        touch_port {},
        accumulated_vscroll_delta {},
        accumulated_hscroll_delta {} {
    }

    // Keep track of alt+ctrl+shift key combo
    int shortcutFlags;

    std::vector<gamepad_t> gamepads;
    std::array<bool, MAX_GAMEPADS> controller_attached {};
    std::array<bool, MAX_GAMEPADS> controller_attach_in_flight {};
    std::array<bool, MAX_GAMEPADS> controller_detach_in_flight {};
    // Worker snapshot copied an attach request that is not yet published or aborted.
    std::array<bool, MAX_GAMEPADS> controller_snapshot_attach {};
    std::unique_ptr<platf::client_input_t> client_context;
    platf::platform_caps::caps_t platform_capabilities {};

    // Session-owned host input state for scoped release/reconciliation.
    std::unordered_map<key_press_id_t, key_hold_t> held_keys;
    std::unordered_map<key_press_id_t, std::uint8_t> held_key_synthetic_modifiers;
    std::unordered_set<key_press_id_t> projected_held_keys;
    std::unordered_map<key_press_id_t, std::uint64_t> projected_key_latest_seq;
    // Predicted-consumed shortcut key-downs whose release may still be owed if
    // dispatch injects an ordinary hold because a modifier injection failed.
    std::unordered_set<key_press_id_t> projected_conditional_shortcut_keys;
    std::array<bool, BUTTON_X2 + 1> projected_held_buttons {};
    std::array<std::uint64_t, BUTTON_X2 + 1> projected_button_latest_seq {};
    std::unordered_set<std::uint32_t> projected_touch_contacts;
    std::unordered_set<std::uint32_t> accepted_touch_contacts;
    std::unordered_set<std::uint32_t> accepted_touch_active_contacts;
    bool projected_pen_contact {};
    std::uint8_t projected_pen_buttons {};
    bool accepted_pen_contact {};
    std::unordered_set<std::uint64_t> projected_controller_touch_contacts;
    std::array<bool, MAX_GAMEPADS> controller_touch_supported_snapshot {};
    std::array<std::int64_t, MAX_GAMEPADS> controller_touch_max_pointer_snapshot {};
    std::array<std::uint32_t, MAX_GAMEPADS> controller_touch_event_mask_snapshot {};
    std::array<bool, MAX_GAMEPADS> controller_touch_pressure_snapshot {};
    std::uint64_t next_hold_transition_seq {};
    controller_projection_t controller_projection {};
    std::map<std::pair<key_press_id_t, std::uint64_t>, pending_key_release_t> pending_key_releases;
    std::pair<key_press_id_t, std::uint64_t> pending_key_release_cursor {};
    std::array<bool, BUTTON_X2 + 1> held_buttons {};
    std::array<std::uint64_t, BUTTON_X2 + 1> held_button_desktops {};
    std::map<std::pair<std::size_t, std::uint64_t>, pending_button_release_t> pending_button_releases;
    bool left_release_pending {};
    std::uint64_t left_release_desktop {};
    bool left_release_right_click_pending {};
    std::uint64_t left_release_right_click_motion_marker {};
    bool left_release_right_click_motion_resolved {};
    bool left_release_right_click_motion_delivered {};
    std::uint64_t left_release_generation {};
    bool release_retry_scheduled {};
    bool release_retry_teardown_passed {};
    bool touch_cancel_pending {};
    bool pen_cancel_pending {};
    std::uint8_t accepted_pen_buttons {};
    bool contact_cancel_retry_scheduled {};
    bool teardown {};
    bool teardown_cleanup_done {};

    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_event;
    platf::feedback_queue_t feedback_queue;

    std::list<queued_input_t> input_queue;
    std::mutex input_queue_lock;
    std::size_t dropped_input_count;
    bool drain_scheduled;
    bool pointer_motion_stale;
    bool reconcile_pending;
    bool reconcile_after_drain;
    bool reconcile_task_pending {};
    bool right_button_down_in_flight {};
    bool has_in_flight_touch_packet {};
    std::uint8_t in_flight_touch_event_type {};
    std::uint32_t in_flight_touch_pointer_id {};
    bool has_in_flight_pen_packet {};
    std::uint8_t in_flight_pen_event_type {};
    std::uint8_t in_flight_pen_buttons {};
    std::array<pending_controller_t, MAX_GAMEPADS> pending_controller {};
    std::array<pending_controller_t, MAX_GAMEPADS> deferred_controller {};
    std::uint64_t next_pointer_motion_sequence {};
    std::uint64_t latest_dropped_pointer_motion_sequence {};
    std::uint64_t last_pointer_motion_fresh_sequence {};
    std::uint64_t last_processed_pointer_motion_sequence {};
    bool last_processed_pointer_motion_delivered {true};
    bool last_processed_pointer_motion_stale {};

    thread_pool_util::ThreadPool::task_id_t mouse_left_button_timeout;

    input::touch_port_t touch_port;

    int32_t accumulated_vscroll_delta;
    int32_t accumulated_hscroll_delta;
  };

  static bool test_fail_controller_allocation {};
  static bool test_controller_touch_override_enabled {};
  static bool test_controller_touch_supported {};
  static bool test_controller_touch_pressure_driven {};
  static bool test_suppress_input_scheduling {};

  bool alloc_gamepad_failed(input_t &input, const platf::gamepad_id_t &id, const platf::gamepad_arrival_t &metadata, platf::feedback_queue_t feedback_queue) {
    (void) input;
    if (test_fail_controller_allocation) {
      return true;
    }
    return platf::alloc_gamepad(platf_input, id, metadata, feedback_queue) != 0;
  }

  bool controller_touch_supported_for_input(input_t &input, int global_index) {
    (void) input;
    if (test_controller_touch_override_enabled) {
      return test_controller_touch_supported;
    }
    return platf::controller_touch_supported(platf_input, global_index);
  }

  std::int64_t controller_touch_max_pointer_for_input(input_t &input, int global_index) {
    (void) input;
    if (test_controller_touch_override_enabled) {
      return test_controller_touch_supported ? 0xFFFFFFFFLL : -1;
    }
    return platf::controller_touch_max_pointer(platf_input, global_index);
  }

  std::uint32_t controller_touch_event_mask_for_input(input_t &input, int global_index) {
    (void) input;
    if (test_controller_touch_override_enabled) {
      return test_controller_touch_supported ? 0xFFFFFFFFu : 0;
    }
    return platf::controller_touch_event_mask(platf_input, global_index);
  }

  bool controller_touch_uses_pressure_for_input(input_t &input, int global_index) {
    (void) input;
    if (test_controller_touch_override_enabled) {
      return test_controller_touch_supported && test_controller_touch_pressure_driven;
    }
    return platf::controller_touch_uses_pressure(platf_input, global_index);
  }

  int pending_shortcut_flags_locked(const input_t &input);

  bool is_pointer_motion(std::uint32_t magic);
  short map_keycode(short keycode);
  bool has_queued_key_release_locked(const input_t &input, key_press_id_t backend_kpid);
  bool has_queued_back_release_locked(const input_t &input, int controller);
  std::optional<std::uint64_t> queued_right_button_down_motion_marker_locked(const input_t &input);
  void repeat_key(std::shared_ptr<input_t> owner, std::uint64_t generation, key_press_id_t client_kpid, key_press_id_t host_kpid, key_press_id_t backend_kpid);
  platf::touch_port_t platform_display_port(const touch_port_t &port);

  // Requires key_press_mutex to be held.
  void clear_key_repeat_tracking() {
    key_press_repeat_id = 0;
    key_press_repeat_owner = nullptr;
    key_press_repeat_client_kpid = 0;
    key_press_repeat_synthetic_modifiers = 0;
    ++key_press_repeat_generation;
  }

  void cancel_key_repeat() {
    task_pool_util::TaskPool::task_id_t task_id {};
    {
      std::lock_guard<std::mutex> lg(key_press_mutex);
      task_id = key_press_repeat_id;
      clear_key_repeat_tracking();
    }
    if (task_id) {
      task_pool.cancel(task_id);
    }
  }

  bool key_repeat_owned_by(const input_t *owner, key_press_id_t client_kpid) {
    std::lock_guard<std::mutex> lg(key_press_mutex);
    return key_press_repeat_owner == owner && key_press_repeat_client_kpid == client_kpid;
  }

  void schedule_key_repeat(
    const std::shared_ptr<input_t> &input,
    key_press_id_t client_kpid,
    key_press_id_t host_kpid,
    key_press_id_t backend_kpid,
    std::uint8_t synthetic_modifiers
  ) {
    cancel_key_repeat();
    if (config::input.key_repeat_delay.count() <= 0) {
      return;
    }

    std::lock_guard<std::mutex> lg(key_press_mutex);
    key_press_repeat_owner = input.get();
    key_press_repeat_client_kpid = client_kpid;
    key_press_repeat_synthetic_modifiers = synthetic_modifiers;
    const auto generation = ++key_press_repeat_generation;
    key_press_repeat_id = task_pool.pushDelayed(
      repeat_key,
      config::input.key_repeat_delay,
      input,
      generation,
      client_kpid,
      host_kpid,
      backend_kpid
    ).task_id;
  }

  // Requires input_queue_lock to be held.
  void clear_deferred_right_click_locked(input_t &input) {
    input.left_release_right_click_pending = false;
    input.left_release_right_click_motion_marker = 0;
    input.left_release_right_click_motion_resolved = false;
    input.left_release_right_click_motion_delivered = false;
  }

  // Requires input_queue_lock to be held.
  void restore_pointer_motion_freshness_after_reconcile_locked(input_t &input) {
    if (input.teardown) {
      return;
    }
    if (input.last_processed_pointer_motion_delivered &&
        !input.last_processed_pointer_motion_stale &&
        input.last_processed_pointer_motion_sequence > input.latest_dropped_pointer_motion_sequence) {
      input.pointer_motion_stale = false;
    }
  }

  void record_pointer_motion_result(
    const std::shared_ptr<input_t> &input,
    std::uint64_t motion_sequence,
    std::uint64_t pointer_motion_dropped_before,
    bool delivered,
    bool absolute_motion
  ) {
    std::lock_guard<std::mutex> lg(input->input_queue_lock);
    input->last_processed_pointer_motion_sequence = motion_sequence;
    input->last_processed_pointer_motion_delivered = delivered;
    if (delivered) {
      const bool motion_newer_than_latest_drop =
        motion_sequence > input->latest_dropped_pointer_motion_sequence;
      if (absolute_motion) {
        // A delivered absolute move restores a known pointer position for the
        // dispatched prefix, even if a later admission drop contaminated the
        // global admission state.
        input->last_processed_pointer_motion_stale = false;
        input->last_pointer_motion_fresh_sequence =
          std::max(input->last_pointer_motion_fresh_sequence, motion_sequence);
        // Only clears global admission staleness if no newer drop exists and
        // reconciliation is not pending.
        if (!input->reconcile_pending && motion_newer_than_latest_drop) {
          input->pointer_motion_stale = false;
        }
      } else {
        const bool prior_drop_taints_prefix =
          pointer_motion_dropped_before > input->last_pointer_motion_fresh_sequence;
        if (!prior_drop_taints_prefix || motion_newer_than_latest_drop) {
          // Relative-motion prefix recovery is independent of global admission
          // staleness: an untainted delivered motion restores an earlier click
          // even if a later admission drop exists. A motion newer than every
          // recorded drop/failure also lets relative-only sessions recover.
          input->last_processed_pointer_motion_stale = false;
          input->last_pointer_motion_fresh_sequence =
            std::max(input->last_pointer_motion_fresh_sequence, motion_sequence);
          if (motion_newer_than_latest_drop && !input->reconcile_pending) {
            input->pointer_motion_stale = false;
          }
        } else {
          // A relative move tainted by a prior drop/failure and not newer than
          // the latest drop cannot restore a known position.
          input->last_processed_pointer_motion_stale = true;
        }
      }
    } else {
      input->latest_dropped_pointer_motion_sequence =
        std::max(input->latest_dropped_pointer_motion_sequence, motion_sequence);
      input->pointer_motion_stale = true;
      input->last_processed_pointer_motion_stale = true;
    }
    if (input->left_release_right_click_pending &&
        !input->left_release_right_click_motion_resolved &&
        input->left_release_right_click_motion_marker > 0 &&
        motion_sequence == input->left_release_right_click_motion_marker) {
      input->left_release_right_click_motion_resolved = true;
      input->left_release_right_click_motion_delivered =
        delivered && !input->last_processed_pointer_motion_stale;
    }
  }

  void mark_discarded_pointer_motion(const std::shared_ptr<input_t> &input, const std::list<queued_input_t> &queue) {
    for (const auto &queued : queue) {
      if (queued.data.size() < sizeof(NV_INPUT_HEADER)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (!is_pointer_motion(util::endian::little(header->magic))) {
        continue;
      }
      input->latest_dropped_pointer_motion_sequence =
        std::max(input->latest_dropped_pointer_motion_sequence, queued.pointer_motion_sequence);
      input->pointer_motion_stale = true;
      if (input->left_release_right_click_pending &&
          !input->left_release_right_click_motion_resolved &&
          input->left_release_right_click_motion_marker > 0 &&
          queued.pointer_motion_sequence <= input->left_release_right_click_motion_marker) {
        input->left_release_right_click_motion_resolved = true;
        input->left_release_right_click_motion_delivered = false;
      }
    }
  }

  // Requires input_queue_lock to be held.
  void apply_projected_controller_touch_transition_locked(
    input_t &input,
    int controller_number,
    const SS_CONTROLLER_TOUCH_PACKET *packet
  ) {
    if (controller_number < 0 || static_cast<std::size_t>(controller_number) >= MAX_GAMEPADS) {
      return;
    }
    const auto prefix = static_cast<std::uint64_t>(controller_number) << 32;
    const auto pointer_id = util::endian::little(packet->pointerId);
    const auto contact_key = prefix | pointer_id;
    if (packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      for (auto it = input.projected_controller_touch_contacts.begin();
           it != input.projected_controller_touch_contacts.end();) {
        if ((*it & 0xFFFFFFFF00000000ULL) == prefix) {
          it = input.projected_controller_touch_contacts.erase(it);
        } else {
          ++it;
        }
      }
      return;
    }
    if (input.controller_touch_pressure_snapshot[controller_number]) {
      const auto pressure = from_clamped_netfloat(packet->pressure, 0.0f, 1.0f);
      if (pressure > 0.5f) {
        if (input.projected_controller_touch_contacts.find(contact_key) == input.projected_controller_touch_contacts.end() &&
            input.projected_controller_touch_contacts.size() < MAX_PROJECTED_CONTROLLER_TOUCH_CONTACTS) {
          input.projected_controller_touch_contacts.insert(contact_key);
        }
      } else {
        input.projected_controller_touch_contacts.erase(contact_key);
      }
      return;
    }
    switch (packet->eventType) {
      case LI_TOUCH_EVENT_DOWN:
        if (input.projected_controller_touch_contacts.find(contact_key) == input.projected_controller_touch_contacts.end() &&
            input.projected_controller_touch_contacts.size() < MAX_PROJECTED_CONTROLLER_TOUCH_CONTACTS) {
          input.projected_controller_touch_contacts.insert(contact_key);
        }
        break;
      case LI_TOUCH_EVENT_UP:
      case LI_TOUCH_EVENT_CANCEL:
        input.projected_controller_touch_contacts.erase(contact_key);
        break;
      default:
        break;
    }
  }

  // Requires input_queue_lock to be held.
  void clear_projected_controller_touch_contacts_locked(input_t &input, std::size_t index) {
    const auto prefix = static_cast<std::uint64_t>(index) << 32;
    for (auto it = input.projected_controller_touch_contacts.begin();
         it != input.projected_controller_touch_contacts.end();) {
      if ((*it & 0xFFFFFFFF00000000ULL) == prefix) {
        it = input.projected_controller_touch_contacts.erase(it);
      } else {
        ++it;
      }
    }
    // Device state was cleared, but later queued transitions may establish new
    // contacts for a replacement device; rebuild projection from those packets in order.
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(SS_CONTROLLER_TOUCH_PACKET)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) != SS_CONTROLLER_TOUCH_MAGIC) {
        continue;
      }
      const auto *packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(queued.data.data());
      if (packet->controllerNumber != index) {
        continue;
      }
      apply_projected_controller_touch_transition_locked(input, static_cast<int>(index), packet);
    }
  }

  // Requires input_queue_lock to be held.
  bool has_queued_controller_lifecycle_locked(const input_t &input, int controller_number) {
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(NV_INPUT_HEADER)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      const auto magic = util::endian::little(header->magic);
      if (magic == SS_CONTROLLER_ARRIVAL_MAGIC && queued.data.size() >= sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
        const auto *packet = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(queued.data.data());
        if (packet->controllerNumber == controller_number) {
          return true;
        }
      } else if (magic == MULTI_CONTROLLER_MAGIC_GEN5 && queued.data.size() >= sizeof(NV_MULTI_CONTROLLER_PACKET)) {
        const auto *packet = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(queued.data.data());
        const bool active = (packet->activeGamepadMask & (1u << packet->controllerNumber)) != 0;
        if (packet->controllerNumber == controller_number && !active) {
          return true;
        }
      }
    }
    return false;
  }

  // Requires input_queue_lock to be held.
  void set_controller_attached_locked(input_t &input, std::size_t index, bool attached) {
    input.controller_attached[index] = attached;
    if (input.controller_projection.latest_sequence[index] == 0) {
      input.controller_projection.attached[index] = attached;
    }
    if (!attached) {
      input.controller_touch_supported_snapshot[index] = false;
      input.controller_touch_max_pointer_snapshot[index] = -1;
      input.controller_touch_event_mask_snapshot[index] = 0;
      input.controller_touch_pressure_snapshot[index] = false;
      clear_projected_controller_touch_contacts_locked(input, index);
    }
  }

  void record_controller_lifecycle(input_t &input, const std::vector<uint8_t> &data) {
    if (data.size() < sizeof(NV_INPUT_HEADER)) {
      return;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(data.data());
    const auto magic = util::endian::little(header->magic);

    if (magic == SS_CONTROLLER_ARRIVAL_MAGIC) {
      if (data.size() < sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
        return;
      }
      const auto *packet = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(data.data());
      if (packet->controllerNumber < 0 || static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
        return;
      }
      auto &pending = input.pending_controller[static_cast<std::size_t>(packet->controllerNumber)];
      if (input.teardown) {
        return;
      }
      pending.attach = true;
      pending.has_arrival = true;
      pending.arrival = platf::gamepad_arrival_t {
        packet->type,
        util::endian::little(packet->capabilities),
        util::endian::little(packet->supportedButtonFlags),
      };
      return;
    }

    if (magic != MULTI_CONTROLLER_MAGIC_GEN5 || data.size() < sizeof(NV_MULTI_CONTROLLER_PACKET)) {
      return;
    }
    const auto *packet = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(data.data());
    if (packet->controllerNumber < 0 || static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
      return;
    }
    const auto index = static_cast<std::size_t>(packet->controllerNumber);
    auto &pending = input.pending_controller[index];
    if (packet->activeGamepadMask & (1u << index)) {
      // Request attach work whenever the slot is unattached (including while an
      // allocation is in flight, so a failed allocation is retried) or a pending
      // detach must be followed by a new attach. Repeated active reports for an
      // already allocated slot must not renew recovery work indefinitely, and
      // teardown never reallocates gamepads.
      const bool needs_attach = pending.detach || input.controller_detach_in_flight[index] ||
        !input.controller_attached[index];
      if (!input.teardown && needs_attach) {
        pending.attach = true;
      }
    } else if (!input.teardown &&
               (input.controller_attached[index] || input.controller_attach_in_flight[index] ||
                input.controller_detach_in_flight[index] || input.controller_snapshot_attach[index] ||
                pending.attach || pending.has_arrival)) {
      // An inactive report cancels any queued or copied snapshot attach. A new
      // detach is only needed when none is in flight, or when the worker's copied
      // replacement attach still has to be aborted before publication.
      pending.attach = false;
      pending.has_arrival = false;
      if (!input.controller_detach_in_flight[index] || input.controller_snapshot_attach[index]) {
        pending.detach = true;
      }
    }
  }

  void record_deferred_controller_lifecycle(input_t &input, const std::vector<uint8_t> &data) {
    if (data.size() < sizeof(NV_INPUT_HEADER)) {
      return;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(data.data());
    const auto magic = util::endian::little(header->magic);

    if (magic == SS_CONTROLLER_ARRIVAL_MAGIC) {
      if (data.size() < sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
        return;
      }
      const auto *packet = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(data.data());
      if (packet->controllerNumber < 0 || static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
        return;
      }
      if (input.teardown) {
        return;
      }
      auto &deferred = input.deferred_controller[static_cast<std::size_t>(packet->controllerNumber)];
      deferred.attach = true;
      deferred.has_arrival = true;
      deferred.arrival = platf::gamepad_arrival_t {
        packet->type,
        util::endian::little(packet->capabilities),
        util::endian::little(packet->supportedButtonFlags),
      };
      return;
    }

    if (magic != MULTI_CONTROLLER_MAGIC_GEN5 || data.size() < sizeof(NV_MULTI_CONTROLLER_PACKET)) {
      return;
    }
    const auto *packet = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(data.data());
    if (packet->controllerNumber < 0 || static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
      return;
    }
    if (input.teardown) {
      return;
    }
    const auto index = static_cast<std::size_t>(packet->controllerNumber);
    auto &deferred = input.deferred_controller[index];
    if (packet->activeGamepadMask & (1u << index)) {
      deferred.attach = true;
    } else {
      deferred.attach = false;
      deferred.has_arrival = false;
      deferred.detach = true;
    }
  }

  // Requires input_queue_lock to be held.
  void apply_deferred_controller_lifecycle_locked(input_t &input) {
    for (std::size_t index = 0; index < input.deferred_controller.size(); ++index) {
      const auto deferred = input.deferred_controller[index];
      input.deferred_controller[index] = pending_controller_t {};
      if (input.teardown) {
        continue;
      }
      auto &pending = input.pending_controller[index];
      if (deferred.detach) {
        if (input.controller_attached[index] || input.controller_attach_in_flight[index] ||
            input.controller_detach_in_flight[index] || input.controller_snapshot_attach[index] ||
            pending.attach || pending.has_arrival) {
          pending.attach = false;
          pending.has_arrival = false;
          if (!input.controller_detach_in_flight[index] || input.controller_snapshot_attach[index]) {
            pending.detach = true;
          }
        }
      }
      if (deferred.has_arrival) {
        pending.attach = true;
        pending.has_arrival = true;
        pending.arrival = deferred.arrival;
      } else if (deferred.attach) {
        const bool needs_attach = pending.detach || input.controller_detach_in_flight[index] ||
          !input.controller_attached[index];
        if (needs_attach) {
          pending.attach = true;
        }
      }
    }
  }

  void collect_controller_lifecycle(
    input_t &input,
    const std::list<queued_input_t> &queue,
    const std::vector<uint8_t> *incoming = nullptr
  ) {
    for (const auto &queued : queue) {
      record_controller_lifecycle(input, queued.data);
    }
    if (incoming) {
      record_controller_lifecycle(input, *incoming);
    }
  }

  bool has_pending_controller_lifecycle_locked(const input_t &input) {
    for (const auto &pending : input.pending_controller) {
      if (pending.detach || pending.attach || pending.has_arrival) {
        return true;
      }
    }
    return false;
  }

  // Requires input_queue_lock to be held.
  void discard_queued_contact_input_locked(input_t &input, bool touch, bool pen) {
    if (!touch && !pen) {
      return;
    }
    if (touch) {
      input.projected_touch_contacts.clear();
    }
    if (pen) {
      input.projected_pen_contact = false;
    }
    for (auto it = input.input_queue.begin(); it != input.input_queue.end();) {
      bool discard = false;
      if (it->data.size() >= sizeof(NV_INPUT_HEADER)) {
        const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(it->data.data());
        const auto magic = util::endian::little(header->magic);
        discard = (touch && magic == SS_TOUCH_MAGIC) || (pen && magic == SS_PEN_MAGIC);
      }
      if (discard) {
        it = input.input_queue.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Requires input_queue_lock to be held.
  bool has_queued_touch_membership_transition_locked(const input_t &input, std::uint32_t pointer_id) {
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(SS_TOUCH_PACKET)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) != SS_TOUCH_MAGIC) {
        continue;
      }
      const auto *packet = reinterpret_cast<const SS_TOUCH_PACKET *>(queued.data.data());
      if (util::endian::little(packet->pointerId) != pointer_id) {
        continue;
      }
      if (packet->eventType == LI_TOUCH_EVENT_DOWN ||
          packet->eventType == LI_TOUCH_EVENT_UP ||
          packet->eventType == LI_TOUCH_EVENT_CANCEL ||
          packet->eventType == LI_TOUCH_EVENT_HOVER_LEAVE ||
          packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
        return true;
      }
    }
    return false;
  }

  // Requires input_queue_lock to be held.
  bool has_queued_pen_packet_locked(const input_t &input) {
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(SS_PEN_PACKET)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) == SS_PEN_MAGIC) {
        return true;
      }
    }
    return false;
  }

  void schedule_contact_cancel_retry(const std::shared_ptr<input_t> &input);

  // Requires input_queue_lock to be held.
  void insert_projected_touch_contact_locked(input_t &input, std::uint32_t pointer_id) {
    if (input.projected_touch_contacts.find(pointer_id) != input.projected_touch_contacts.end()) {
      return;
    }
    if (input.projected_touch_contacts.size() < MAX_PROJECTED_TOUCH_CONTACTS) {
      input.projected_touch_contacts.insert(pointer_id);
    }
  }

  // Requires input_queue_lock to be held.
  void apply_queued_touch_membership_projection_locked(input_t &input) {
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(SS_TOUCH_PACKET)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) != SS_TOUCH_MAGIC) {
        continue;
      }
      const auto *packet = reinterpret_cast<const SS_TOUCH_PACKET *>(queued.data.data());
      const auto pointer_id = util::endian::little(packet->pointerId);
      switch (packet->eventType) {
        case LI_TOUCH_EVENT_DOWN:
          insert_projected_touch_contact_locked(input, pointer_id);
          break;
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
          input.projected_touch_contacts.erase(pointer_id);
          break;
        case LI_TOUCH_EVENT_CANCEL_ALL:
          input.projected_touch_contacts.clear();
          break;
        default:
          break;
      }
    }
  }

  // Requires input_queue_lock to be held.
  void sync_projected_touch_after_backend_cancel_locked(
    input_t &input,
    bool preserve_current,
    std::uint8_t event_type,
    std::uint32_t pointer_id
  ) {
    input.projected_touch_contacts.clear();
    if (preserve_current &&
        (event_type == LI_TOUCH_EVENT_HOVER ||
         event_type == LI_TOUCH_EVENT_DOWN ||
         event_type == LI_TOUCH_EVENT_MOVE) &&
        input.accepted_touch_contacts.find(pointer_id) != input.accepted_touch_contacts.end()) {
      insert_projected_touch_contact_locked(input, pointer_id);
    }
    apply_queued_touch_membership_projection_locked(input);
  }

  // Requires input_queue_lock to be held.
  void record_accepted_touch_event_locked(input_t &input, std::uint8_t event_type, std::uint32_t pointer_id, bool backend_cancelled_all) {
    if (backend_cancelled_all) {
      input.accepted_touch_contacts.clear();
      input.accepted_touch_active_contacts.clear();
    }
    switch (event_type) {
      case LI_TOUCH_EVENT_HOVER:
        if (input.accepted_touch_contacts.size() < MAX_ACCEPTED_TOUCH_CONTACTS) {
          input.accepted_touch_contacts.insert(pointer_id);
        }
        break;
      case LI_TOUCH_EVENT_DOWN:
      case LI_TOUCH_EVENT_MOVE:
        if (input.accepted_touch_contacts.size() < MAX_ACCEPTED_TOUCH_CONTACTS) {
          input.accepted_touch_contacts.insert(pointer_id);
        }
        input.accepted_touch_active_contacts.insert(pointer_id);
        break;
      case LI_TOUCH_EVENT_UP:
      case LI_TOUCH_EVENT_CANCEL:
      case LI_TOUCH_EVENT_HOVER_LEAVE:
        input.accepted_touch_contacts.erase(pointer_id);
        input.accepted_touch_active_contacts.erase(pointer_id);
        break;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        input.accepted_touch_contacts.clear();
        input.accepted_touch_active_contacts.clear();
        break;
    }
    if (backend_cancelled_all) {
      sync_projected_touch_after_backend_cancel_locked(input, true, event_type, pointer_id);
    }
  }

  void sync_failed_touch_delivery(const std::shared_ptr<input_t> &input, std::uint32_t pointer_id, std::uint8_t event_type) {
    // CANCEL_ALL always cancels every host contact, so it is unconditionally
    // terminal. Per-pointer releases are terminal only when the pointer still
    // has retained accepted state; a stray release for an absent pointer must
    // not trigger a cancellation that also tears down other active contacts.
    bool terminal_event = event_type == LI_TOUCH_EVENT_CANCEL_ALL;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      const bool active_contact =
        input->accepted_touch_active_contacts.find(pointer_id) != input->accepted_touch_active_contacts.end();
      const bool retained_accepted =
        input->accepted_touch_contacts.find(pointer_id) != input->accepted_touch_contacts.end();
      if ((event_type == LI_TOUCH_EVENT_UP || event_type == LI_TOUCH_EVENT_CANCEL) &&
          retained_accepted) {
        // A release of a contact we still own must be recovered.
        terminal_event = true;
      }
      if ((event_type == LI_TOUCH_EVENT_HOVER_LEAVE || event_type == LI_TOUCH_EVENT_HOVER) &&
          active_contact) {
        // The failed hover transition attempted to release an actual contact.
        terminal_event = true;
      }
      if (terminal_event) {
        input->touch_cancel_pending = true;
        discard_queued_contact_input_locked(*input, true, false);
      } else if (event_type == LI_TOUCH_EVENT_HOVER_LEAVE) {
        // A hover-only slot is removed by the backend without needing cancellation.
        input->accepted_touch_contacts.erase(pointer_id);
        input->accepted_touch_active_contacts.erase(pointer_id);
        input->projected_touch_contacts.erase(pointer_id);
      } else if (!has_queued_touch_membership_transition_locked(*input, pointer_id)) {
        if (retained_accepted) {
          // A failed motion or release attempt does not remove an already-accepted
          // host contact; keep it projected so later motion remains a no-op.
          insert_projected_touch_contact_locked(*input, pointer_id);
        } else if (event_type == LI_TOUCH_EVENT_HOVER ||
                   event_type == LI_TOUCH_EVENT_DOWN ||
                   event_type == LI_TOUCH_EVENT_MOVE ||
                   event_type == LI_TOUCH_EVENT_UP ||
                   event_type == LI_TOUCH_EVENT_CANCEL) {
          // A rejected new contact or a stray release for an absent pointer must
          // not remain in projected membership.
          input->projected_touch_contacts.erase(pointer_id);
        }
      }
    }
    if (terminal_event) {
      schedule_contact_cancel_retry(input);
    }
  }

  bool update_contact_cancellations(
    const std::shared_ptr<input_t> &input,
    bool attempt_touch,
    bool attempt_pen
  ) {
    if (!input->client_context || !platf_input.get()) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->touch_cancel_pending = false;
      input->pen_cancel_pending = false;
      return true;
    }

    platf::touch_port_t abs_port {};
    if (input->touch_port) {
      abs_port = platform_display_port(input->touch_port);
    } else {
      abs_port.width = 1;
      abs_port.height = 1;
      abs_port.scale_x = 1.0f;
      abs_port.scale_y = 1.0f;
    }

    bool touch_ok = true;
    if (attempt_touch) {
      platf::touch_input_t touch {};
      touch.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
      touch_ok = platf::touch_update(input->client_context.get(), abs_port, touch);
    }

    bool pen_ok = true;
    if (attempt_pen) {
      platf::pen_input_t pen {};
      pen.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
      pen.toolType = LI_TOOL_TYPE_UNKNOWN;
      pen.tilt = LI_TILT_UNKNOWN;
      pen.rotation = LI_ROT_UNKNOWN;
      pen_ok = platf::pen_update(input->client_context.get(), abs_port, pen);
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (attempt_touch) {
        input->touch_cancel_pending = !touch_ok;
        if (touch_ok) {
          input->projected_touch_contacts.clear();
          input->accepted_touch_contacts.clear();
          input->accepted_touch_active_contacts.clear();
        }
      }
      if (attempt_pen) {
        input->pen_cancel_pending = !pen_ok;
        if (pen_ok) {
          input->accepted_pen_buttons = 0;
          input->accepted_pen_contact = false;
          input->projected_pen_contact = false;
          input->projected_pen_buttons = 0;
        }
      }
      discard_queued_contact_input_locked(*input, input->touch_cancel_pending, input->pen_cancel_pending);
    }
    return touch_ok && pen_ok;
  }

  bool cancel_session_contacts(const std::shared_ptr<input_t> &input) {
    return update_contact_cancellations(input, true, true);
  }

  bool retry_pending_contact_cancellations(const std::shared_ptr<input_t> &input) {
    bool touch_pending = false;
    bool pen_pending = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      touch_pending = input->touch_cancel_pending;
      pen_pending = input->pen_cancel_pending;
    }
    if (!touch_pending && !pen_pending) {
      return true;
    }
    return update_contact_cancellations(input, touch_pending, pen_pending);
  }

  void process_contact_cancel_retry(std::shared_ptr<input_t> input);

  void schedule_contact_cancel_retry(const std::shared_ptr<input_t> &input) {
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->contact_cancel_retry_scheduled || input->teardown || !platf_input.get() ||
          !(input->touch_cancel_pending || input->pen_cancel_pending)) {
        return;
      }
      input->contact_cancel_retry_scheduled = true;
    }
    task_pool.pushDelayed([input]() {
      process_contact_cancel_retry(input);
    }, 50ms);
  }

  void process_contact_cancel_retry(std::shared_ptr<input_t> input) {
    bool pending = false;
    bool teardown = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->contact_cancel_retry_scheduled = false;
      pending = input->touch_cancel_pending || input->pen_cancel_pending;
      teardown = input->teardown;
    }
    if (!pending || teardown || !platf_input.get()) {
      return;
    }
    if (!retry_pending_contact_cancellations(input)) {
      schedule_contact_cancel_retry(input);
    }
  }

  bool has_pending_releases_locked(const input_t &input) {
    if (!input.pending_key_releases.empty()) {
      return true;
    }
    if (!input.pending_button_releases.empty()) {
      return true;
    }
    return false;
  }

  bool has_unattempted_releases_locked(const input_t &input) {
    for (const auto &[client_kpid, pending] : input.pending_key_releases) {
      (void) client_kpid;
      if (!pending.attempted) {
        return true;
      }
    }
    return false;
  }

  void prune_key_press_state_locked(key_press_id_t backend_kpid) {
    auto it = key_press.find(backend_kpid);
    if (it != key_press.end() && it->second.active_count == 0 && it->second.pending_release_count == 0) {
      key_press.erase(it);
    }
  }

  bool attempt_key_release(const std::shared_ptr<input_t> &input, key_press_id_t client_kpid, std::uint64_t desktop) {
    key_press_id_t host_kpid = 0;
    key_press_id_t backend_kpid = 0;
    std::uint64_t epoch = 0;
    {
      std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
      auto pit = input->pending_key_releases.find(key_release_key(client_kpid, desktop));
      if (pit == input->pending_key_releases.end()) {
        return true;
      }
      host_kpid = pit->second.host_kpid;
      backend_kpid = pit->second.backend_kpid;
      epoch = pit->second.epoch;

      auto sit = key_press.find(backend_kpid);
      if (sit == key_press.end()) {
        input->pending_key_releases.erase(pit);
        return true;
      }
      if (key_epoch_for(sit->second, desktop) != epoch) {
        const auto pending = pit->second;
        input->pending_key_releases.erase(pit);
        remove_key_pending_ownership(sit->second, pending);
        prune_key_press_state_locked(backend_kpid);
        return true;
      }
      if (desktop_active_count(sit->second.desktop_active_counts, desktop) > 0) {
        const auto pending = pit->second;
        input->pending_key_releases.erase(pit);
        remove_key_pending_ownership(sit->second, pending);
        prune_key_press_state_locked(backend_kpid);
        return true;
      }
      if (sit->second.pending_release_count == 0) {
        const auto pending = pit->second;
        input->pending_key_releases.erase(pit);
        remove_key_pending_ownership(sit->second, pending);
        prune_key_press_state_locked(backend_kpid);
        return true;
      }
      pit->second.attempted = true;
      if (desktop != 0) {
        const auto current_desktop = platf::input_desktop_identity();
        if (current_desktop != desktop) {
          return false;
        }
      }
      const bool delivered = platf_input.get() &&
        platf::keyboard_update(platf_input, vk_from_kpid(host_kpid), true, flags_from_kpid(host_kpid), desktop);
      if (!delivered) {
        if (key_epoch_for(sit->second, desktop) == epoch) {
          if (sit->second.pending_release_count == 0) {
            sit->second.pending_release_count = 1;
          }
        }
        return false;
      }

      const auto pending = pit->second;
      const bool current_epoch = key_epoch_for(sit->second, desktop) == epoch;
      input->pending_key_releases.erase(key_release_key(client_kpid, desktop));
      remove_key_pending_ownership(sit->second, pending);
      if (current_epoch) {
        prune_key_press_state_locked(backend_kpid);
      }
      return true;
    }
  }

  void prune_mouse_press_state_locked(std::size_t button) {
    auto &state = mouse_press[button];
    if (state.active_count == 0 && state.pending_release_count == 0) {
      state = mouse_button_state_t {};
    }
  }

  bool attempt_button_release(const std::shared_ptr<input_t> &input, std::size_t button, std::uint64_t desktop) {
    std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
    auto pit = input->pending_button_releases.find(button_release_key(button, desktop));
    if (pit == input->pending_button_releases.end()) {
      return true;
    }
    const auto epoch = pit->second.epoch;
    auto &state = mouse_press[button];
    if (mouse_epoch_for(state, desktop) != epoch) {
      // A newer press superseded this pending cleanup; discard without touching it.
      input->pending_button_releases.erase(pit);
      if (state.pending_release_count > 0) {
        --state.pending_release_count;
      }
      prune_mouse_press_state_locked(button);
      return true;
    }
    if (desktop_active_count(state.desktop_active_counts, desktop) > 0) {
      // Never release a newer active hold through a stale cleanup record.
      input->pending_button_releases.erase(pit);
      if (state.pending_release_count > 0) {
        --state.pending_release_count;
      }
      prune_mouse_press_state_locked(button);
      return true;
    }
    if (state.pending_release_count == 0) {
      input->pending_button_releases.erase(pit);
      prune_mouse_press_state_locked(button);
      return true;
    }
    if (desktop != 0) {
      const auto current_desktop = platf::input_desktop_identity();
      if (current_desktop != desktop) {
        // Retain the original-desktop release obligation and retry later instead
        // of injecting an up event on the wrong desktop or discarding it.
        return false;
      }
    }

    const bool delivered = platf_input.get() && platf::button_mouse(platf_input, static_cast<int>(button), true, desktop);
    if (!delivered) {
      if (mouse_epoch_for(state, desktop) == epoch && state.pending_release_count == 0) {
        state.pending_release_count = 1;
      }
      return false;
    }

    if (mouse_epoch_for(state, desktop) == epoch) {
      if (state.pending_release_count > 0) {
        --state.pending_release_count;
      }
      input->pending_button_releases.erase(button_release_key(button, desktop));
      prune_mouse_press_state_locked(button);
    } else {
      input->pending_button_releases.erase(button_release_key(button, desktop));
    }
    return true;
  }

  void discard_pending_releases(input_t &input) {
    std::scoped_lock lg(key_press_mutex, mouse_press_mutex, input.input_queue_lock);
    for (const auto &[key, pending] : input.pending_key_releases) {
      (void) key;
      auto sit = key_press.find(pending.backend_kpid);
      if (sit != key_press.end()) {
        remove_key_pending_ownership(sit->second, pending);
      }
      prune_key_press_state_locked(pending.backend_kpid);
    }
    input.pending_key_releases.clear();
    input.pending_key_release_cursor = {};
    for (const auto &entry : input.pending_button_releases) {
      const auto button = entry.first.first;
      auto &state = mouse_press[button];
      if (state.pending_release_count > 0) {
        --state.pending_release_count;
      }
      prune_mouse_press_state_locked(button);
    }
    input.pending_button_releases.clear();
  }

  void process_release_retry(std::shared_ptr<input_t> input);
  void retry_pending_releases(const std::shared_ptr<input_t> &input, bool reschedule);
  void schedule_release_retry(const std::shared_ptr<input_t> &input);

  void schedule_release_retry(const std::shared_ptr<input_t> &input) {
    bool platform_gone = false;
    bool teardown_done = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (!platf_input.get()) {
        platform_gone = true;
      } else if (input->teardown && input->release_retry_teardown_passed) {
        teardown_done = true;
      } else if (input->release_retry_scheduled || !has_pending_releases_locked(*input)) {
        return;
      } else {
        input->release_retry_scheduled = true;
      }
    }
    if (platform_gone || teardown_done) {
      discard_pending_releases(*input);
      return;
    }
    task_pool.pushDelayed([input]() {
      process_release_retry(input);
    }, 50ms);
  }

  void retry_pending_releases(const std::shared_ptr<input_t> &input, bool reschedule) {
    std::vector<std::pair<key_press_id_t, std::uint64_t>> key_releases;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      auto &pending = input->pending_key_releases;
      if (pending.empty()) {
        input->pending_key_release_cursor = {};
      } else {
        key_releases.reserve(std::min(pending.size(), RELEASE_RETRY_BATCH_LIMIT));
        const auto start = pending.lower_bound(input->pending_key_release_cursor);
        auto it = start;
        bool wrapped = false;
        std::pair<key_press_id_t, std::uint64_t> last_processed {};
        while (key_releases.size() < RELEASE_RETRY_BATCH_LIMIT) {
          if (it == pending.end()) {
            if (wrapped || start == pending.begin()) {
              break;
            }
            it = pending.begin();
            wrapped = true;
          }
          key_releases.push_back(it->first);
          last_processed = it->first;
          ++it;
        }
        if (!key_releases.empty()) {
          const auto next = pending.upper_bound(last_processed);
          input->pending_key_release_cursor = next == pending.end() ?
            std::pair<key_press_id_t, std::uint64_t> {} : next->first;
        }
      }
    }

    for (const auto &[client_kpid, desktop] : key_releases) {
      bool still_pending = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        still_pending = input->pending_key_releases.find(key_release_key(client_kpid, desktop)) != input->pending_key_releases.end();
      }
      if (still_pending) {
        attempt_key_release(input, client_kpid, desktop);
      }
    }

    std::vector<std::pair<std::size_t, std::uint64_t>> button_releases;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      for (const auto &entry : input->pending_button_releases) {
        const auto button = entry.first.first;
        if (button == BUTTON_LEFT && input->left_release_pending) {
          // A delayed-left release timer will handle this pending release.
          continue;
        }
        button_releases.emplace_back(button, entry.first.second);
      }
    }
    for (const auto &[button, desktop] : button_releases) {
      attempt_button_release(input, button, desktop);
    }

    if (reschedule) {
      schedule_release_retry(input);
    }
  }

  void process_release_retry(std::shared_ptr<input_t> input) {
    bool platform_gone = false;
    bool teardown = false;
    bool teardown_cleanup_done = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->release_retry_scheduled = false;
      platform_gone = !platf_input.get();
      teardown = input->teardown;
      teardown_cleanup_done = input->teardown_cleanup_done;
    }
    if (platform_gone) {
      discard_pending_releases(*input);
      return;
    }
    if (teardown) {
      if (!teardown_cleanup_done) {
        // Cleanup may not have collected held keys into pending releases yet.
        // Keep existing cleanup retries alive without consuming the teardown cutoff.
        retry_pending_releases(input, true);
        return;
      }
      bool unattempted = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        unattempted = has_unattempted_releases_locked(*input);
      }
      if (unattempted) {
        // Continue bounded batches while any release has not yet been attempted.
        // Failed releases are marked attempted and do not extend this loop.
        retry_pending_releases(input, true);
        return;
      }
      bool run_pass = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        if (!input->release_retry_teardown_passed) {
          input->release_retry_teardown_passed = true;
          run_pass = true;
        }
      }
      if (run_pass) {
        // Allow one bounded teardown pass for failed releases, then clear pending
        // flags and stop retaining the context in retry tasks.
        retry_pending_releases(input, false);
      }
      discard_pending_releases(*input);
      return;
    }
    // Live-session retries continue until pending releases drain.
    retry_pending_releases(input, true);
  }

  void inject_deferred_right_click(const std::shared_ptr<input_t> &input) {
    if (!platf_input.get()) {
      return;
    }

    bool attempt_superseded_release = false;
    bool schedule_retry = false;
    std::uint64_t previous_desktop = 0;
    {
      // Apply the same shared right-button ownership rules as normal temporary
      // right-click dispatch. Keep ownership serialized across the synthetic
      // down/up pair so another session cannot join or release in between.
      std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
      auto &state = mouse_press[BUTTON_RIGHT];
      const auto current_desktop = platf::input_desktop_identity();
#ifdef _WIN32
      if (current_desktop == 0) {
        // Unknown desktop cannot safely determine shared temporary-click ownership.
        return;
      }
#endif
      if (desktop_active_count(state.desktop_active_counts, current_desktop) > 0 ||
          input->held_buttons[BUTTON_RIGHT]) {
        // Another session already holds right down on this desktop; skip the
        // synthetic pair rather than releasing that other session's hold.
        return;
      }

      const auto pending_key = button_release_key(BUTTON_RIGHT, current_desktop);
      const auto pending_it = input->pending_button_releases.find(pending_key);
      const bool superseded_pending = pending_it != input->pending_button_releases.end();
      previous_desktop = current_desktop;
      std::uint64_t superseded_epoch = superseded_pending ? pending_it->second.epoch : mouse_epoch_for(state, current_desktop);
      if (superseded_pending) {
        input->pending_button_releases.erase(pending_it);
        if (state.pending_release_count > 0) {
          --state.pending_release_count;
        }
        superseded_epoch = bump_mouse_epoch(state, current_desktop);
      }

      std::uint64_t down_desktop = 0;
      if (!platf::button_mouse(platf_input, BUTTON_RIGHT, false, current_desktop, &down_desktop)) {
        if (superseded_pending && mouse_epoch_for(state, current_desktop) == superseded_epoch &&
            desktop_active_count(state.desktop_active_counts, current_desktop) == 0) {
          input->pending_button_releases[pending_key] = pending_button_release_t {previous_desktop, superseded_epoch, false};
          ++state.pending_release_count;
          attempt_superseded_release = true;
        }
      } else {
        if (platf::button_mouse(platf_input, BUTTON_RIGHT, true, down_desktop)) {
          if (desktop_active_count(state.desktop_active_counts, down_desktop) == 0) {
            prune_mouse_press_state_locked(BUTTON_RIGHT);
          }
        } else if (desktop_active_count(state.desktop_active_counts, down_desktop) == 0) {
          const auto down_key = button_release_key(BUTTON_RIGHT, down_desktop);
          auto down_pending = input->pending_button_releases.find(down_key);
          if (down_pending != input->pending_button_releases.end()) {
            input->pending_button_releases.erase(down_pending);
            if (state.pending_release_count > 0) {
              --state.pending_release_count;
            }
          }
          const auto down_epoch = bump_mouse_epoch(state, down_desktop);
          input->pending_button_releases[down_key] = pending_button_release_t {down_desktop, down_epoch, false};
          ++state.pending_release_count;
          schedule_retry = true;
        }
      }
    }

    if (attempt_superseded_release) {
      if (!attempt_button_release(input, BUTTON_RIGHT, previous_desktop)) {
        schedule_release_retry(input);
      }
    } else if (schedule_retry) {
      schedule_release_retry(input);
    }
  }

  bool complete_delayed_left_release(
    const std::shared_ptr<input_t> &input,
    std::optional<std::uint64_t> expected_generation = std::nullopt,
    std::optional<std::uint64_t> *handled_desktop = nullptr
  ) {
    bool attempt_release = false;
    std::uint64_t attempt_desktop = 0;
    bool inject_right_click = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (!input->left_release_pending) {
        clear_deferred_right_click_locked(*input);
        return false;
      }
      if (expected_generation && *expected_generation != input->left_release_generation) {
        return false;
      }
      if (expected_generation &&
          input->mouse_left_button_timeout != DISABLE_LEFT_BUTTON_DELAY &&
          (queued_right_button_down_motion_marker_locked(*input) ||
           input->right_button_down_in_flight)) {
        // Keep the delayed left release behind any already-admitted or in-flight
        // right-button down so right-click still takes the temporary-click
        // workaround path. Never replace the relative-mode sentinel with a timer
        // handle.
        input->mouse_left_button_timeout = task_pool.pushDelayed([input, generation = *expected_generation]() {
          complete_delayed_left_release(input, generation);
        }, 10ms).task_id;
        return false;
      }
      if (input->left_release_right_click_pending) {
        // Replay only when the deferred right-down's required pointer motion was
        // actually delivered. A discarded/failed/stale or still-unresolved motion
        // suppresses the synthetic click instead of clicking at a stale position.
        const bool motion_ready = input->left_release_right_click_motion_resolved &&
          input->left_release_right_click_motion_delivered;
        clear_deferred_right_click_locked(*input);
        inject_right_click = motion_ready && !input->teardown &&
          input->mouse_left_button_timeout != DISABLE_LEFT_BUTTON_DELAY &&
          !input->held_buttons[BUTTON_RIGHT];
      }
      input->left_release_pending = false;
      if (input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY) {
        input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
      }
      ++input->left_release_generation;
      attempt_desktop = input->left_release_desktop;
      const auto pending_it = input->pending_button_releases.find(button_release_key(BUTTON_LEFT, attempt_desktop));
      if (pending_it != input->pending_button_releases.end()) {
        attempt_release = true;
        if (handled_desktop) {
          // Report the desktop whose left release this call actually attempts so
          // callers skip only that pending pair, not every left release.
          *handled_desktop = attempt_desktop;
        }
      }
    }
    if (inject_right_click) {
      inject_deferred_right_click(input);
    }
    if (attempt_release && !attempt_button_release(input, BUTTON_LEFT, attempt_desktop)) {
      schedule_release_retry(input);
    }
    return true;
  }

  void release_owned_mouse(const std::shared_ptr<input_t> &input) {
    std::optional<std::uint64_t> handled_left_desktop;
    const bool completed_left_release = complete_delayed_left_release(input, std::nullopt, &handled_left_desktop);
    std::vector<std::pair<std::size_t, std::uint64_t>> pending;
    {
      std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
      for (std::size_t x = 0; x < input->held_buttons.size(); ++x) {
        if (input->held_buttons[x]) {
          input->held_buttons[x] = false;
          const auto desktop = input->held_button_desktops[x];
          auto &state = mouse_press[x];
          if (state.active_count > 0) {
            --state.active_count;
            decrement_desktop_active(state.desktop_active_counts, desktop);
            if (desktop_active_count(state.desktop_active_counts, desktop) == 0) {
              const auto key = button_release_key(x, desktop);
              const auto epoch = mouse_epoch_for(state, desktop);
              auto existing = input->pending_button_releases.find(key);
              if (existing != input->pending_button_releases.end() && existing->second.epoch != epoch) {
                input->pending_button_releases.erase(existing);
                if (state.pending_release_count > 0) {
                  --state.pending_release_count;
                }
                existing = input->pending_button_releases.end();
              }
              if (existing == input->pending_button_releases.end()) {
                ++state.pending_release_count;
                input->pending_button_releases[key] = pending_button_release_t {desktop, epoch, false};
              }
            }
          }
        }
      }
      input->projected_held_buttons = input->held_buttons;
      input->projected_button_latest_seq.fill(0);
      for (const auto &entry : input->pending_button_releases) {
        pending.push_back(entry.first);
      }
    }
    for (const auto &[button, desktop] : pending) {
      if (completed_left_release && handled_left_desktop &&
          button == BUTTON_LEFT && desktop == *handled_left_desktop) {
        continue;
      }
      attempt_button_release(input, button, desktop);
    }
    schedule_release_retry(input);
  }

  void release_owned_keys(const std::shared_ptr<input_t> &input) {
    std::vector<std::pair<key_press_id_t, std::uint64_t>> release_attempts;
    bool cancel_repeat = false;
    bool teardown = false;
    {
      std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
      teardown = input->teardown;
      for (const auto &[client_kpid, hold] : input->held_keys) {
        auto sit = key_press.find(hold.backend_kpid);
        if (sit == key_press.end() || sit->second.active_count == 0) {
          continue;
        }
        --sit->second.active_count;
        decrement_desktop_active(sit->second.desktop_active_counts, hold.desktop_identity);
        if (desktop_active_count(sit->second.desktop_active_counts, hold.desktop_identity) == 0) {
          const auto key = key_release_key(client_kpid, hold.desktop_identity);
          const auto epoch = key_epoch_for(sit->second, hold.desktop_identity);
          auto existing = input->pending_key_releases.find(key);
          if (existing != input->pending_key_releases.end() && existing->second.epoch != epoch) {
            const auto obsolete = existing->second;
            input->pending_key_releases.erase(existing);
            remove_key_pending_ownership(sit->second, obsolete);
            existing = input->pending_key_releases.end();
          }
          if (existing == input->pending_key_releases.end()) {
            pending_key_release_t pending {
              hold.host_kpid,
              hold.backend_kpid,
              epoch,
              hold.desktop_identity,
            };
            add_key_pending_ownership(sit->second, pending);
            input->pending_key_releases[key] = pending;
          }
        }
      }
      if (key_press_repeat_owner == input.get()) {
        cancel_repeat = true;
      }
      input->held_keys.clear();
      input->held_key_synthetic_modifiers.clear();
      input->projected_held_keys.clear();
      input->projected_conditional_shortcut_keys.clear();
      input->projected_key_latest_seq.clear();
      release_attempts.reserve(std::min(input->pending_key_releases.size(), RELEASE_RETRY_BATCH_LIMIT));
      for (const auto &[key, pending] : input->pending_key_releases) {
        (void) pending;
        release_attempts.push_back(key);
        if (release_attempts.size() >= RELEASE_RETRY_BATCH_LIMIT) {
          break;
        }
      }
    }
    if (cancel_repeat) {
      cancel_key_repeat();
    }
    for (const auto &[client_kpid, desktop] : release_attempts) {
      attempt_key_release(input, client_kpid, desktop);
    }
    if (teardown) {
      // On teardown, finish all unattempted batches now so process exit cannot
      // drop a delayed continuation and leave host keys pressed.
      while (true) {
        std::vector<std::pair<key_press_id_t, std::uint64_t>> more_releases;
        {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          for (const auto &[key, pending] : input->pending_key_releases) {
            if (!pending.attempted) {
              more_releases.push_back(key);
              if (more_releases.size() >= RELEASE_RETRY_BATCH_LIMIT) {
                break;
              }
            }
          }
        }
        if (more_releases.empty()) {
          break;
        }
        for (const auto &[client_kpid, desktop] : more_releases) {
          attempt_key_release(input, client_kpid, desktop);
        }
      }
    }
    schedule_release_retry(input);
  }

  void cancel_gamepad_touch(int global_index, std::size_t controller_index) {
    if (!platf_input.get()) {
      return;
    }
    platf::gamepad_touch_t touch {};
    touch.id.globalIndex = global_index;
    touch.id.clientRelativeIndex = static_cast<std::uint8_t>(controller_index);
    touch.eventType = LI_TOUCH_EVENT_CANCEL_ALL;
    platf::gamepad_touch(platf_input, touch);
  }

  void reconcile_owned_gamepads(
    const std::shared_ptr<input_t> &input,
    const std::array<pending_controller_t, MAX_GAMEPADS> &pending
  ) {
    for (std::size_t index = 0; index < input->gamepads.size(); ++index) {
      auto &gamepad = input->gamepads[index];
      const auto &meta = pending[index];
      bool teardown = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        teardown = input->teardown;
      }
      cancel_back_timeout(gamepad);

      if ((meta.detach || teardown) && gamepad.id >= 0) {
        const int id = gamepad.id;
        {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          gamepad.id = -1;
          set_controller_attached_locked(*input, index, false);
        }
        cancel_gamepad_touch(id, index);
        if (platf_input.get()) {
          free_gamepad(platf_input, id);
        } else {
          free_id(gamepadMask, id);
        }
      }

      if (meta.detach) {
        // The old device is gone (or there was nothing to free); record_controller_lifecycle
        // may now rely on controller_attached for future active reports.
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->controller_detach_in_flight[index] = false;
      }

      if (!teardown && config::input.controller && gamepad.id < 0 && (meta.has_arrival || meta.attach) && platf_input.get()) {
        auto id = alloc_id(gamepadMask);
        if (id >= 0) {
          const auto arrival = meta.has_arrival ? meta.arrival : platf::gamepad_arrival_t {};
          bool allow_alloc = false;
          {
            std::lock_guard<std::mutex> lg(input->input_queue_lock);
            allow_alloc = !input->teardown;
            if (allow_alloc) {
              input->controller_attach_in_flight[index] = true;
            }
          }
          if (!allow_alloc) {
            free_id(gamepadMask, id);
          } else if (alloc_gamepad_failed(*input, {id, static_cast<std::uint8_t>(index)}, arrival, input->feedback_queue)) {
            {
              std::lock_guard<std::mutex> lg(input->input_queue_lock);
              input->controller_attach_in_flight[index] = false;
            }
            free_id(gamepadMask, id);
          } else {
            const bool touch_supported = controller_touch_supported_for_input(*input, id);
            const std::int64_t touch_max_pointer = controller_touch_max_pointer_for_input(*input, id);
            const std::uint32_t touch_event_mask = controller_touch_event_mask_for_input(*input, id);
            const bool touch_pressure = controller_touch_uses_pressure_for_input(*input, id);
            bool abort_alloc = false;
            {
              std::lock_guard<std::mutex> lg(input->input_queue_lock);
              input->controller_attach_in_flight[index] = false;
              abort_alloc = input->teardown || input->pending_controller[index].detach;
              if (abort_alloc) {
                gamepad.id = -1;
                set_controller_attached_locked(*input, index, false);
              } else {
                gamepad.id = id;
                set_controller_attached_locked(*input, index, true);
                input->controller_touch_supported_snapshot[index] = touch_supported;
                input->controller_touch_max_pointer_snapshot[index] = touch_max_pointer;
                input->controller_touch_event_mask_snapshot[index] = touch_event_mask;
                input->controller_touch_pressure_snapshot[index] = touch_pressure;
                // A lifecycle report recorded while this allocation was in
                // flight is satisfied by the published gamepad.
                input->pending_controller[index].attach = false;
                input->pending_controller[index].has_arrival = false;
              }
            }
            if (abort_alloc) {
              if (platf_input.get()) {
                free_gamepad(platf_input, id);
              } else {
                free_id(gamepadMask, id);
              }
            }
          }
        }
      }

      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->controller_snapshot_attach[index] = false;
      }

      if (gamepad.id >= 0 && platf_input.get()) {
        cancel_gamepad_touch(gamepad.id, index);
        {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          clear_projected_controller_touch_contacts_locked(*input, index);
        }
        platf::gamepad_update(platf_input, gamepad.id, platf::gamepad_state_t {});
      }
      gamepad.gamepad_state = {};
      gamepad.back_button_state = button_state_e::NONE;
    }
  }

  void reconcile_task_run(std::shared_ptr<input_t> input, bool full_cleanup) {
    auto run_full_cleanup = [&]() {
      release_owned_mouse(input);
      release_owned_keys(input);
      cancel_session_contacts(input);
      bool teardown = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        teardown = input->teardown;
      }
      if (teardown) {
        // This was the final contact-cancel attempt while platform input is valid.
        // Dispose the per-client context on the input worker so release retry tasks
        // cannot keep it alive past platform input destruction. Destroying the
        // synthetic pointer devices cancels any contacts that could not be injected.
        input->client_context.reset();
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->touch_cancel_pending = false;
        input->pen_cancel_pending = false;
        input->teardown_cleanup_done = true;
      }
    };

    if (full_cleanup) {
      run_full_cleanup();
    }

    for (std::size_t pass = 0;; ++pass) {
      bool teardown_cleanup_needed = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        teardown_cleanup_needed = input->teardown && !input->teardown_cleanup_done;
      }
      if (teardown_cleanup_needed) {
        run_full_cleanup();
      }

      if (!full_cleanup || pass > 0) {
        retry_pending_contact_cancellations(input);
      }

      std::array<pending_controller_t, MAX_GAMEPADS> pending {};
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        for (std::size_t index = 0; index < input->pending_controller.size(); ++index) {
          if (input->controller_attach_in_flight[index]) {
            // An ordinary allocation is still in flight. Keep its pending
            // lifecycle intact so the allocation can observe a detach before
            // publishing instead of recovery consuming it first.
            continue;
          }
          pending[index] = input->pending_controller[index];
          if (input->pending_controller[index].detach) {
            // Active reports arriving while the worker frees the old device must
            // queue a replacement attach rather than observing the stale slot.
            input->controller_detach_in_flight[index] = true;
          }
          if (input->pending_controller[index].attach ||
              input->pending_controller[index].has_arrival) {
            input->controller_snapshot_attach[index] = true;
          }
          input->pending_controller[index] = pending_controller_t {};
        }
      }
      reconcile_owned_gamepads(input, pending);

      bool done = false;
      bool contact_pending = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        bool any_attached = false;
        for (const bool attached : input->controller_attached) {
          if (attached) {
            any_attached = true;
            break;
          }
        }
        contact_pending = input->touch_cancel_pending || input->pen_cancel_pending;
        const bool teardown_work_pending = input->teardown && !input->teardown_cleanup_done;
        if (!has_pending_controller_lifecycle_locked(*input) && !contact_pending &&
            !teardown_work_pending && !(input->teardown && any_attached)) {
          input->shortcutFlags = 0;
          restore_pointer_motion_freshness_after_reconcile_locked(*input);
          input->reconcile_pending = false;
          input->reconcile_task_pending = false;
          done = true;
        }
      }
      if (done) {
        return;
      }
      if (pass + 1 >= RECONCILE_LIFECYCLE_PASS_LIMIT) {
        if (contact_pending) {
          bool clear_recovery = false;
          {
            std::lock_guard<std::mutex> lg(input->input_queue_lock);
            const bool lifecycle_pending = has_pending_controller_lifecycle_locked(*input);
            const bool teardown = input->teardown;
            if (!teardown && !lifecycle_pending) {
              input->shortcutFlags = 0;
              restore_pointer_motion_freshness_after_reconcile_locked(*input);
              input->reconcile_pending = false;
              input->reconcile_task_pending = false;
              clear_recovery = true;
            }
          }
          if (clear_recovery) {
            schedule_contact_cancel_retry(input);
            return;
          }
          // Keep worker ownership while a detach or teardown arrived during
          // recovery so its cleanup is not lost.
          task_pool.pushDelayed([input]() {
            reconcile_task_run(input, false);
          }, 50ms);
        } else {
          bool attach_in_flight = false;
          {
            std::lock_guard<std::mutex> lg(input->input_queue_lock);
            for (const bool in_flight : input->controller_attach_in_flight) {
              if (in_flight) {
                attach_in_flight = true;
                break;
              }
            }
          }
          if (attach_in_flight) {
            task_pool.pushDelayed([input]() {
              reconcile_task_run(input, false);
            }, 50ms);
          } else {
            task_pool.push([input]() {
              reconcile_task_run(input, false);
            });
          }
        }
        return;
      }
    }
  }

  void reconcile_input(std::shared_ptr<input_t> input) {
    thread_pool_util::ThreadPool::task_id_t timeout_id {};
    bool schedule_task = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      const auto timeout = input->mouse_left_button_timeout;
      if (timeout > DISABLE_LEFT_BUTTON_DELAY) {
        input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
        timeout_id = timeout;
      }
      ++input->left_release_generation;
      if (!input->reconcile_task_pending) {
        input->reconcile_task_pending = true;
        schedule_task = true;
      }
    }
    if (timeout_id) {
      task_pool.cancel(timeout_id);
    }
    if (schedule_task) {
      task_pool.push([input]() {
        reconcile_task_run(input, true);
      });
    }
  }

  /**
   * @brief Whether a VKEY is consumed by apply_shortcut().
   * @param keyCode The client VKEY code.
   * @return True if the key can trigger a client shortcut.
   */
  inline bool is_shortcut_key(short keyCode) {
    constexpr auto VK_F1 = 0x70;
    constexpr auto VK_F13 = 0x7C;
    return (keyCode >= VK_F1 && keyCode <= VK_F13) || keyCode == 0x4E;
  }

  /**
   * @brief Apply shortcut based on VKEY
   * @param keyCode The VKEY code
   * @return 0 if no shortcut applied, > 0 if shortcut applied.
   */
  inline int apply_shortcut(short keyCode) {
    constexpr auto VK_F1 = 0x70;
    constexpr auto VK_F13 = 0x7C;

    BOOST_LOG(debug) << "Apply Shortcut: 0x"sv << util::hex((std::uint8_t) keyCode).to_string_view();

    if (keyCode >= VK_F1 && keyCode <= VK_F13) {
      mail::man->event<int>(mail::switch_display)->raise(keyCode - VK_F1);
      return 1;
    }

    switch (keyCode) {
      case 0x4E /* VKEY_N */:
        display_cursor = !display_cursor;
        return 1;
    }

    return 0;
  }

  void print(PNV_REL_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin relative mouse move packet--"sv << std::endl
      << "deltaX ["sv << util::endian::big(packet->deltaX) << ']' << std::endl
      << "deltaY ["sv << util::endian::big(packet->deltaY) << ']' << std::endl
      << "--end relative mouse move packet--"sv;
  }

  void print(PNV_ABS_MOUSE_MOVE_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin absolute mouse move packet--"sv << std::endl
      << "x      ["sv << util::endian::big(packet->x) << ']' << std::endl
      << "y      ["sv << util::endian::big(packet->y) << ']' << std::endl
      << "width  ["sv << util::endian::big(packet->width) << ']' << std::endl
      << "height ["sv << util::endian::big(packet->height) << ']' << std::endl
      << "--end absolute mouse move packet--"sv;
  }

  void print(PNV_MOUSE_BUTTON_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse button packet--"sv << std::endl
      << "action ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "button ["sv << util::hex(packet->button).to_string_view() << ']' << std::endl
      << "--end mouse button packet--"sv;
  }

  void print(PNV_SCROLL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse scroll packet--"sv << std::endl
      << "scrollAmt1 ["sv << util::endian::big(packet->scrollAmt1) << ']' << std::endl
      << "--end mouse scroll packet--"sv;
  }

  void print(PSS_HSCROLL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin mouse hscroll packet--"sv << std::endl
      << "scrollAmount ["sv << util::endian::big(packet->scrollAmount) << ']' << std::endl
      << "--end mouse hscroll packet--"sv;
  }

  void print(PNV_KEYBOARD_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin keyboard packet--"sv << std::endl
      << "keyAction ["sv << util::hex(packet->header.magic).to_string_view() << ']' << std::endl
      << "keyCode ["sv << util::hex(packet->keyCode).to_string_view() << ']' << std::endl
      << "modifiers ["sv << util::hex(packet->modifiers).to_string_view() << ']' << std::endl
      << "flags ["sv << util::hex(packet->flags).to_string_view() << ']' << std::endl
      << "--end keyboard packet--"sv;
  }

  void print(PNV_UNICODE_PACKET packet) {
    std::string text(packet->text, util::endian::big(packet->header.size) - sizeof(packet->header.magic));
    BOOST_LOG(debug)
      << "--begin unicode packet--"sv << std::endl
      << "text ["sv << text << ']' << std::endl
      << "--end unicode packet--"sv;
  }

  void print(PNV_MULTI_CONTROLLER_PACKET packet) {
    // Moonlight spams controller packet even when not necessary
    BOOST_LOG(verbose)
      << "--begin controller packet--"sv << std::endl
      << "controllerNumber ["sv << packet->controllerNumber << ']' << std::endl
      << "activeGamepadMask ["sv << util::hex(packet->activeGamepadMask).to_string_view() << ']' << std::endl
      << "buttonFlags ["sv << util::hex((uint32_t) packet->buttonFlags | (packet->buttonFlags2 << 16)).to_string_view() << ']' << std::endl
      << "leftTrigger ["sv << util::hex(packet->leftTrigger).to_string_view() << ']' << std::endl
      << "rightTrigger ["sv << util::hex(packet->rightTrigger).to_string_view() << ']' << std::endl
      << "leftStickX ["sv << packet->leftStickX << ']' << std::endl
      << "leftStickY ["sv << packet->leftStickY << ']' << std::endl
      << "rightStickX ["sv << packet->rightStickX << ']' << std::endl
      << "rightStickY ["sv << packet->rightStickY << ']' << std::endl
      << "--end controller packet--"sv;
  }

  /**
   * @brief Prints a touch packet.
   * @param packet The touch packet.
   */
  void print(PSS_TOUCH_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin touch packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "--end touch packet--"sv;
  }

  /**
   * @brief Prints a pen packet.
   * @param packet The pen packet.
   */
  void print(PSS_PEN_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin pen packet--"sv << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "toolType ["sv << util::hex(packet->toolType).to_string_view() << ']' << std::endl
      << "penButtons ["sv << util::hex(packet->penButtons).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressureOrDistance ["sv << from_netfloat(packet->pressureOrDistance) << ']' << std::endl
      << "contactAreaMajor ["sv << from_netfloat(packet->contactAreaMajor) << ']' << std::endl
      << "contactAreaMinor ["sv << from_netfloat(packet->contactAreaMinor) << ']' << std::endl
      << "rotation ["sv << (uint32_t) packet->rotation << ']' << std::endl
      << "tilt ["sv << (uint32_t) packet->tilt << ']' << std::endl
      << "--end pen packet--"sv;
  }

  /**
   * @brief Prints a controller arrival packet.
   * @param packet The controller arrival packet.
   */
  void print(PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin controller arrival packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "type ["sv << util::hex(packet->type).to_string_view() << ']' << std::endl
      << "capabilities ["sv << util::hex(packet->capabilities).to_string_view() << ']' << std::endl
      << "supportedButtonFlags ["sv << util::hex(packet->supportedButtonFlags).to_string_view() << ']' << std::endl
      << "--end controller arrival packet--"sv;
  }

  /**
   * @brief Prints a controller touch packet.
   * @param packet The controller touch packet.
   */
  void print(PSS_CONTROLLER_TOUCH_PACKET packet) {
    BOOST_LOG(debug)
      << "--begin controller touch packet--"sv << std::endl
      << "controllerNumber ["sv << (uint32_t) packet->controllerNumber << ']' << std::endl
      << "eventType ["sv << util::hex(packet->eventType).to_string_view() << ']' << std::endl
      << "pointerId ["sv << util::hex(packet->pointerId).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "pressure ["sv << from_netfloat(packet->pressure) << ']' << std::endl
      << "--end controller touch packet--"sv;
  }

  /**
   * @brief Prints a controller motion packet.
   * @param packet The controller motion packet.
   */
  void print(PSS_CONTROLLER_MOTION_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller motion packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "motionType ["sv << util::hex(packet->motionType).to_string_view() << ']' << std::endl
      << "x ["sv << from_netfloat(packet->x) << ']' << std::endl
      << "y ["sv << from_netfloat(packet->y) << ']' << std::endl
      << "z ["sv << from_netfloat(packet->z) << ']' << std::endl
      << "--end controller motion packet--"sv;
  }

  /**
   * @brief Prints a controller battery packet.
   * @param packet The controller battery packet.
   */
  void print(PSS_CONTROLLER_BATTERY_PACKET packet) {
    BOOST_LOG(verbose)
      << "--begin controller battery packet--"sv << std::endl
      << "controllerNumber ["sv << util::hex(packet->controllerNumber).to_string_view() << ']' << std::endl
      << "batteryState ["sv << util::hex(packet->batteryState).to_string_view() << ']' << std::endl
      << "batteryPercentage ["sv << util::hex(packet->batteryPercentage).to_string_view() << ']' << std::endl
      << "--end controller battery packet--"sv;
  }

  void print(void *payload) {
    auto header = (PNV_INPUT_HEADER) payload;

    switch (util::endian::little(header->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        print((PNV_REL_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_MOVE_ABS_MAGIC:
        print((PNV_ABS_MOUSE_MOVE_PACKET) payload);
        break;
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        print((PNV_MOUSE_BUTTON_PACKET) payload);
        break;
      case SCROLL_MAGIC_GEN5:
        print((PNV_SCROLL_PACKET) payload);
        break;
      case SS_HSCROLL_MAGIC:
        print((PSS_HSCROLL_PACKET) payload);
        break;
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
        print((PNV_KEYBOARD_PACKET) payload);
        break;
      case UTF8_TEXT_EVENT_MAGIC:
        print((PNV_UNICODE_PACKET) payload);
        break;
      case MULTI_CONTROLLER_MAGIC_GEN5:
        print((PNV_MULTI_CONTROLLER_PACKET) payload);
        break;
      case SS_TOUCH_MAGIC:
        print((PSS_TOUCH_PACKET) payload);
        break;
      case SS_PEN_MAGIC:
        print((PSS_PEN_PACKET) payload);
        break;
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        print((PSS_CONTROLLER_ARRIVAL_PACKET) payload);
        break;
      case SS_CONTROLLER_TOUCH_MAGIC:
        print((PSS_CONTROLLER_TOUCH_PACKET) payload);
        break;
      case SS_CONTROLLER_MOTION_MAGIC:
        print((PSS_CONTROLLER_MOTION_PACKET) payload);
        break;
      case SS_CONTROLLER_BATTERY_MAGIC:
        print((PSS_CONTROLLER_BATTERY_PACKET) payload);
        break;
    }
  }

  void passthrough(
    std::shared_ptr<input_t> &input,
    PNV_REL_MOUSE_MOVE_PACKET packet,
    std::uint64_t motion_sequence,
    std::uint64_t pointer_motion_dropped_before
  ) {
    if (!config::input.mouse) {
      return;
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->mouse_left_button_timeout = DISABLE_LEFT_BUTTON_DELAY;
    }
    const bool delivered = platf::move_mouse(platf_input, util::endian::big(packet->deltaX), util::endian::big(packet->deltaY), 0);
    record_pointer_motion_result(input, motion_sequence, pointer_motion_dropped_before, delivered, false);
  }

  touch_scale_t compute_touch_scale(int stream_width, int stream_height, int display_width, int display_height) {
    if (stream_width <= 0 || stream_height <= 0 || display_width <= 0 || display_height <= 0) {
      return {1.0f, 1.0f, 0.0f, 0.0f, (float) std::max(stream_width, 0), (float) std::max(stream_height, 0)};
    }

    float wt = stream_width;
    float ht = stream_height;
    float wd = display_width;
    float hd = display_height;

    // The encoder aspect-fits the display into the stream
    auto scalar = std::min(wt / wd, ht / hd);
    auto content_width = wd * scalar;
    auto content_height = hd * scalar;

    return {
      wd / content_width,
      hd / content_height,
      (wt - content_width) * 0.5f,
      (ht - content_height) * 0.5f,
      content_width,
      content_height,
    };
  }

  touch_port_t make_touch_port(int offset_x, int offset_y, int stream_width, int stream_height, int display_width, int display_height, int env_width, int env_height, int virtual_x, int virtual_y, float scale_x, float scale_y) {
    return touch_port_t {
      {offset_x, offset_y, stream_width, stream_height, virtual_x, virtual_y, scale_x, scale_y},
      env_width,
      env_height,
      display_width,
      display_height,
      compute_touch_scale(stream_width, stream_height, display_width, display_height),
    };
  }

  std::pair<float, float> client_to_display(const touch_port_t &port, float x, float y) {
    auto &scale = port.scale;

    // Client normalized -> client stream pixels, clamped to the active video area
    float sx = std::clamp(x, 0.0f, 1.0f) * port.width;
    float sy = std::clamp(y, 0.0f, 1.0f) * port.height;
    sx = std::clamp(sx, scale.content_x, scale.content_x + scale.content_width);
    sy = std::clamp(sy, scale.content_y, scale.content_y + scale.content_height);

    // Client stream pixels -> host display pixels
    return {
      std::clamp((sx - scale.content_x) * scale.scale_x, 0.0f, (float) port.display_width),
      std::clamp((sy - scale.content_y) * scale.scale_y, 0.0f, (float) port.display_height),
    };
  }

  std::pair<float, float> client_contact_area_scalar(const touch_port_t &port) {
    return {port.width * port.scale.scale_x, port.height * port.scale.scale_y};
  }

  platf::touch_port_t platform_touch_port(const touch_port_t &port) {
    return {port.offset_x, port.offset_y, port.env_width, port.env_height, port.virtual_x, port.virtual_y, port.scale_x, port.scale_y};
  }

  platf::touch_port_t platform_display_port(const touch_port_t &port) {
    return {port.offset_x, port.offset_y, port.display_width, port.display_height, port.virtual_x, port.virtual_y, port.scale_x, port.scale_y, port.env_width, port.env_height};
  }

  /**
   * @brief Converts normalized client coordinates into display-local host pixels using the current touch port.
   * @param input The input context.
   * @param x Normalized client X coordinate (0..1).
   * @param y Normalized client Y coordinate (0..1).
   * @return The host-relative coordinate pair if a touchport is available.
   */
  std::optional<std::pair<float, float>> client_to_touchport(std::shared_ptr<input_t> &input, float x, float y) {
    auto &touch_port_event = input->touch_port_event;
    auto &touch_port = input->touch_port;
    if (touch_port_event->peek()) {
      touch_port = *touch_port_event->pop();
    }
    if (!touch_port) {
      BOOST_LOG(verbose) << "Ignoring early absolute input without a touch port"sv;
      return std::nullopt;
    }

    return client_to_display(touch_port, x, y);
  }

  /**
   * @brief Multiply a polar coordinate pair by a cartesian scaling factor.
   * @param r The radial coordinate.
   * @param angle The angular coordinate (radians).
   * @param scalar The scalar cartesian coordinate pair.
   * @return The scaled radial coordinate.
   */
  float multiply_polar_by_cartesian_scalar(float r, float angle, const std::pair<float, float> &scalar) {
    // Convert polar to cartesian coordinates
    float x = r * std::cos(angle);
    float y = r * std::sin(angle);

    // Scale the values
    x *= scalar.first;
    y *= scalar.second;

    // Convert the result back to a polar radial coordinate
    return std::sqrt(std::pow(x, 2) + std::pow(y, 2));
  }

  std::pair<float, float> scale_client_contact_area(const std::pair<float, float> &val, uint16_t rotation, const std::pair<float, float> &scalar) {
    // If the rotation is unknown, we'll just scale both axes equally by using
    // a 45-degree angle for our scaling calculations
    float angle = rotation == LI_ROT_UNKNOWN ? (M_PI / 4) : (rotation * (M_PI / 180));

    // If we have a major but not a minor axis, treat the touch as circular
    float major = val.first;
    float minor = val.second != 0.0f ? val.second : val.first;

    // The minor axis is perpendicular to major axis so the angle must be rotated by 90 degrees
    return {multiply_polar_by_cartesian_scalar(major, angle, scalar), multiply_polar_by_cartesian_scalar(minor, angle + (M_PI / 2), scalar)};
  }

  void passthrough(
    std::shared_ptr<input_t> &input,
    PNV_ABS_MOUSE_MOVE_PACKET packet,
    std::uint64_t motion_sequence,
    std::uint64_t pointer_motion_dropped_before
  ) {
    if (!config::input.mouse) {
      return;
    }

    const auto width = (float) util::endian::big(packet->width);
    const auto height = (float) util::endian::big(packet->height);

    // Prevent divide by zero; reject before mutating the left-button delay state.
    if (width <= 0.0f || height <= 0.0f) {
      BOOST_LOG(warning) << "Moonlight passed invalid dimensions"sv;
      record_pointer_motion_result(input, motion_sequence, pointer_motion_dropped_before, false, true);

      return;
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->mouse_left_button_timeout == DISABLE_LEFT_BUTTON_DELAY) {
        input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
      }
    }

    float x = util::endian::big(packet->x);
    float y = util::endian::big(packet->y);

    auto tpcoords = client_to_touchport(input, x / width, y / height);
    if (!tpcoords) {
      record_pointer_motion_result(input, motion_sequence, pointer_motion_dropped_before, false, true);
      return;
    }

    auto abs_port = platform_touch_port(input->touch_port);

    const bool delivered = platf::abs_mouse(platf_input, abs_port, tpcoords->first, tpcoords->second, 0);
    record_pointer_motion_result(input, motion_sequence, pointer_motion_dropped_before, delivered, true);
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_MOUSE_BUTTON_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    auto release = util::endian::little(packet->header.magic) == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5;
    auto button = util::endian::big(packet->button);
    if (button < BUTTON_LEFT || button > BUTTON_X2) {
      BOOST_LOG(warning) << "Ignoring invalid mouse button ["sv << button << ']';
      return;
    }

    if (release) {
      bool attempt_release = false;
      std::uint64_t release_desktop = 0;
      bool delayed_left = false;
      bool displaced_left_release = false;
      std::uint64_t displaced_left_desktop = 0;
      {
        std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
        if (!input->held_buttons[button]) {
          return;
        }
        input->held_buttons[button] = false;
        const auto released_desktop = input->held_button_desktops[button];

        auto &state = mouse_press[button];
        if (state.active_count == 0) {
          return;
        }
        --state.active_count;
        decrement_desktop_active(state.desktop_active_counts, released_desktop);
        if (desktop_active_count(state.desktop_active_counts, released_desktop) == 0) {
          const auto key = button_release_key(button, released_desktop);
          const auto epoch = mouse_epoch_for(state, released_desktop);
          auto existing = input->pending_button_releases.find(key);
          if (existing != input->pending_button_releases.end() && existing->second.epoch != epoch) {
            input->pending_button_releases.erase(existing);
            if (state.pending_release_count > 0) {
              --state.pending_release_count;
            }
            existing = input->pending_button_releases.end();
          }
          if (existing == input->pending_button_releases.end()) {
            ++state.pending_release_count;
            input->pending_button_releases[key] = pending_button_release_t {released_desktop, epoch, false};
          }
          attempt_release = true;
          release_desktop = released_desktop;

          /**
           * When Moonlight sends mouse input through absolute coordinates,
           * it's possible that BUTTON_RIGHT is pressed down immediately after releasing BUTTON_LEFT.
           * As a result, Sunshine will left-click on hyperlinks in the browser before right-clicking
           *
           * This can be solved by delaying BUTTON_LEFT, however, any delay on input is undesirable during gaming
           * As a compromise, Sunshine will only put delays on BUTTON_LEFT when
           * absolute mouse coordinates have been sent.
           *
           * Try to make sure BUTTON_RIGHT gets called before BUTTON_LEFT is released.
           *
           * input->mouse_left_button_timeout can only be unset
           * when the last mouse coordinates were absolute
           */
          if (button == BUTTON_LEFT) {
            if (!input->mouse_left_button_timeout) {
              const auto generation = ++input->left_release_generation;
              input->left_release_pending = true;
              input->left_release_desktop = released_desktop;
              delayed_left = true;
              attempt_release = false;
              input->mouse_left_button_timeout = task_pool.pushDelayed([input, generation]() {
                complete_delayed_left_release(input, generation);
              }, 10ms).task_id;
            } else {
              const bool had_pending_left_release = input->left_release_pending;
              if (had_pending_left_release && input->left_release_desktop != released_desktop) {
                // Invalidate the old timer via the generation bump, but keep the
                // displaced desktop's pending release processable.
                displaced_left_release = true;
                displaced_left_desktop = input->left_release_desktop;
              }
              ++input->left_release_generation;
              input->left_release_pending = false;
              clear_deferred_right_click_locked(*input);
              if (had_pending_left_release && input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY) {
                input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
              }
            }
          }
        }
      }
      bool retry_needed = false;
      if (!delayed_left) {
        if (attempt_release && !attempt_button_release(input, button, release_desktop)) {
          retry_needed = true;
        }
        if (displaced_left_release &&
            !attempt_button_release(input, BUTTON_LEFT, displaced_left_desktop)) {
          retry_needed = true;
        }
      }
      if (retry_needed) {
        schedule_release_retry(input);
      }
      return;
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->held_buttons[button]) {
        return;
      }
    }

    if (button == BUTTON_LEFT) {
      bool handle_delayed_left = false;
      std::uint64_t delayed_epoch = 0;
      std::uint64_t delayed_desktop = 0;
      {
        std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
        const auto current_desktop = platf::input_desktop_identity();
        auto left_pending = input->pending_button_releases.find(button_release_key(BUTTON_LEFT, current_desktop));
        if (input->left_release_pending && left_pending != input->pending_button_releases.end()) {
          auto &state = mouse_press[BUTTON_LEFT];
          delayed_desktop = current_desktop;
          const auto local_epoch = left_pending->second.epoch;
          if (desktop_active_count(state.desktop_active_counts, delayed_desktop) == 0 &&
              state.pending_release_count > 0 &&
              mouse_epoch_for(state, delayed_desktop) == local_epoch) {
            handle_delayed_left = true;
            delayed_epoch = local_epoch;
          }
          input->left_release_pending = false;
          clear_deferred_right_click_locked(*input);
          ++input->left_release_generation;
          if (input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY) {
            input->mouse_left_button_timeout = ENABLE_LEFT_BUTTON_DELAY;
          }
        }
      }
      if (handle_delayed_left) {
        if (!attempt_button_release(input, BUTTON_LEFT, delayed_desktop)) {
          bool reclaimed = false;
          {
            std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
            const auto saved_desktop = delayed_desktop;
            const auto current_desktop = saved_desktop != 0 ? platf::input_desktop_identity() : 0;
            const bool same_known_desktop =
              saved_desktop != 0 && current_desktop != 0 && current_desktop == saved_desktop;
            if (same_known_desktop) {
              // The delayed up failed on the same known desktop; reclaim retained
              // ownership without a duplicate down.
              auto &state = mouse_press[BUTTON_LEFT];
              if (mouse_epoch_for(state, saved_desktop) == delayed_epoch &&
                  desktop_active_count(state.desktop_active_counts, saved_desktop) == 0) {
                bump_mouse_epoch(state, saved_desktop);
                const auto key = button_release_key(BUTTON_LEFT, saved_desktop);
                if (input->pending_button_releases.erase(key) > 0 && state.pending_release_count > 0) {
                  --state.pending_release_count;
                }
                ++state.active_count;
                increment_desktop_active(state.desktop_active_counts, saved_desktop);
                input->held_buttons[BUTTON_LEFT] = true;
                input->held_button_desktops[BUTTON_LEFT] = saved_desktop;
                reclaimed = true;
              }
            }
          }
          if (reclaimed) {
            return;
          }
          // Different or unknown desktop: preserve the pending release and continue
          // through the replacement-down path below.
        }
      }
    }

    enum class mouse_press_action_e {
      RECLAIMED_PENDING,
      SHARED_ACTIVE,
      SHARED_ACTIVE_FRESH_DOWN,
      RESUMED_AFTER_PENDING,
      FRESH_DOWN,
    };
    auto action = mouse_press_action_e::FRESH_DOWN;
    std::uint64_t action_desktop = 0;
    std::uint64_t expected_desktop = 0;

    {
      std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
      const auto current_desktop = platf::input_desktop_identity();
      expected_desktop = current_desktop;
      auto local_pending = input->pending_button_releases.find(button_release_key(button, current_desktop));
      const bool has_local_pending = local_pending != input->pending_button_releases.end();
      const auto saved_desktop = current_desktop;
      const auto local_epoch = has_local_pending ? local_pending->second.epoch : 0;
      auto &state = mouse_press[button];
      const bool state_active = state.active_count > 0;
      const bool state_pending = state.pending_release_count > 0;

      if (has_local_pending && state_pending &&
          desktop_active_count(state.desktop_active_counts, saved_desktop) == 0 &&
          mouse_epoch_for(state, saved_desktop) == local_epoch) {
        const bool same_known_desktop =
          saved_desktop != 0 && current_desktop != 0 && current_desktop == saved_desktop;
        if (!same_known_desktop) {
          // Keep the previous pending cleanup intact until the replacement down
          // succeeds so a rejected press does not lose the release obligation.
          action = mouse_press_action_e::RESUMED_AFTER_PENDING;
        } else {
          // Reclaiming this session's own pending release keeps the backend button down.
          action_desktop = saved_desktop;
          bump_mouse_epoch(state, saved_desktop);
          if (state.pending_release_count > 0) {
            --state.pending_release_count;
          }
          ++state.active_count;
          increment_desktop_active(state.desktop_active_counts, saved_desktop);
          state.desktop_identity = saved_desktop;
          input->pending_button_releases.erase(local_pending);
          action = mouse_press_action_e::RECLAIMED_PENDING;
        }
      } else if (state_active) {
        const auto current_desktop = platf::input_desktop_identity();
        expected_desktop = current_desktop;
        const bool same_desktop_active =
          desktop_active_count(state.desktop_active_counts, current_desktop) > 0;
        if (!same_desktop_active) {
          action = mouse_press_action_e::SHARED_ACTIVE_FRESH_DOWN;
        } else {
          action_desktop = current_desktop;
          ++state.active_count;
          increment_desktop_active(state.desktop_active_counts, current_desktop);
          action = mouse_press_action_e::SHARED_ACTIVE;
        }
      } else if (state_pending) {
        // Keep pending-release cleanup intact until the replacement down succeeds.
        action = mouse_press_action_e::RESUMED_AFTER_PENDING;
      } else {
        action = mouse_press_action_e::FRESH_DOWN;
      }
    }

    if (action == mouse_press_action_e::RECLAIMED_PENDING ||
        action == mouse_press_action_e::SHARED_ACTIVE) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->held_buttons[button] = true;
      input->held_button_desktops[button] = action_desktop;
      return;
    }

    if (button == BUTTON_RIGHT) {
      bool left_delay_pending = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        left_delay_pending = input->mouse_left_button_timeout > DISABLE_LEFT_BUTTON_DELAY;
      }
      if (left_delay_pending) {
#ifdef _WIN32
        if (expected_desktop == 0) {
          // Unknown desktop cannot safely determine shared temporary-click ownership.
          return;
        }
#endif
        std::uint64_t down_desktop = 0;
        const bool down_ok = platf_input.get() && platf::button_mouse(platf_input, BUTTON_RIGHT, false, expected_desktop, &down_desktop);
        if (!down_ok) {
          // Rejected replacement down: leave the previous pending cleanup intact.
          return;
        }
        const auto down_key = button_release_key(BUTTON_RIGHT, down_desktop);
        const auto down_epoch = [&]() {
          std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
          auto &state = mouse_press[BUTTON_RIGHT];
          // Replacement down was delivered: retire only same-desktop pending cleanup.
          auto pending = input->pending_button_releases.find(down_key);
          if (pending != input->pending_button_releases.end()) {
            input->pending_button_releases.erase(pending);
            if (state.pending_release_count > 0) {
              --state.pending_release_count;
            }
          }
          return bump_mouse_epoch(state, down_desktop);
        }();
        const bool up_ok = platf::button_mouse(platf_input, BUTTON_RIGHT, true, down_desktop);
        if (!up_ok) {
          bool schedule_retry = false;
          {
            std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
            auto &state = mouse_press[BUTTON_RIGHT];
            if (desktop_active_count(state.desktop_active_counts, down_desktop) == 0) {
              input->pending_button_releases[down_key] = pending_button_release_t {down_desktop, down_epoch, false};
              ++state.pending_release_count;
              schedule_retry = true;
            }
          }
          if (schedule_retry) {
            schedule_release_retry(input);
          }
        } else {
          std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
          prune_mouse_press_state_locked(BUTTON_RIGHT);
        }
        return;
      }
    }

    std::uint64_t used_desktop = 0;
    const bool down_ok = platf_input.get() && platf::button_mouse(platf_input, button, false, expected_desktop, &used_desktop);
    if (!down_ok) {
      // Rejected replacement down: leave the previous pending cleanup intact,
      // but ensure any retained pending release still has a retry path.
      bool has_retained_pending = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        for (const auto &entry : input->pending_button_releases) {
          if (entry.first.first == button) {
            has_retained_pending = true;
            break;
          }
        }
      }
      if (has_retained_pending) {
        schedule_release_retry(input);
      }
      return;
    }
    const auto down_desktop = used_desktop;

    {
      std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
      auto &state = mouse_press[button];
      const auto key = button_release_key(button, down_desktop);
      auto existing_pending = input->pending_button_releases.find(key);
      if (existing_pending != input->pending_button_releases.end()) {
        input->pending_button_releases.erase(existing_pending);
        if (state.pending_release_count > 0) {
          --state.pending_release_count;
        }
      }
      bump_mouse_epoch(state, down_desktop);
      if (action == mouse_press_action_e::SHARED_ACTIVE_FRESH_DOWN || state.active_count > 0) {
        ++state.active_count;
        increment_desktop_active(state.desktop_active_counts, down_desktop);
      } else {
        state.active_count = 1;
        state.desktop_active_counts.clear();
        increment_desktop_active(state.desktop_active_counts, down_desktop);
      }
      state.desktop_identity = down_desktop;
      input->held_buttons[button] = true;
      input->held_button_desktops[button] = down_desktop;
    }
  }

  short map_keycode(short keycode) {
    auto it = config::input.keybindings.find(keycode);
    if (it != std::end(config::input.keybindings)) {
      return it->second;
    }

    return keycode;
  }

  void classify_queued_input(queued_input_t &entry) {
    entry.released_key_kpid = 0;
    entry.has_released_key = false;
    entry.released_back_controller = -1;
    entry.right_button_down = false;
    entry.hold_transition = hold_transition_e::NONE;
    entry.hold_key_kpid = 0;
    entry.hold_button = -1;
    entry.hold_transition_seq = 0;
    entry.controller_transition = controller_transition_t {};
    if (entry.data.size() < sizeof(NV_INPUT_HEADER)) {
      return;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(entry.data.data());
    const auto magic = util::endian::little(header->magic);
    switch (magic) {
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC: {
        if (entry.data.size() < sizeof(NV_KEYBOARD_PACKET)) {
          return;
        }
        const auto *packet = reinterpret_cast<const NV_KEYBOARD_PACKET *>(entry.data.data());
        const auto keyCode = packet->keyCode & 0x00FF;
        entry.hold_key_kpid = make_kpid(keyCode, packet->flags);
        entry.hold_transition = magic == KEY_DOWN_EVENT_MAGIC ? hold_transition_e::KEY_DOWN : hold_transition_e::KEY_UP;
        if (magic == KEY_UP_EVENT_MAGIC) {
          const auto host_key = static_cast<uint16_t>(map_keycode(static_cast<short>(keyCode)));
          const auto backend_key = platf::keyboard_key_identity(host_key, packet->flags);
          if (!backend_key) {
            entry.hold_transition = hold_transition_e::NONE;
            return;
          }
          entry.released_key_kpid = make_kpid(*backend_key, platf::keyboard_ownership_flags(host_key, packet->flags));
          entry.has_released_key = true;
        }
        break;
      }
      case MULTI_CONTROLLER_MAGIC_GEN5: {
        if (entry.data.size() < sizeof(NV_MULTI_CONTROLLER_PACKET)) {
          return;
        }
        const auto *packet = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(entry.data.data());
        if (packet->controllerNumber < 0 ||
            static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
          return;
        }
        const bool controller_active = (packet->activeGamepadMask & (1u << packet->controllerNumber)) != 0;
        entry.controller_transition.controller_number = packet->controllerNumber;
        entry.controller_transition.attached = controller_active;
        if (controller_active && (packet->buttonFlags & platf::BACK)) {
          return;
        }
        // Inactive-mask reports detach the controller even if BACK is still set,
        // and active reports without BACK are releases; both must prevent a queued
        // detach/release from synthesizing Back->Home.
        entry.released_back_controller = packet->controllerNumber;
        break;
      }
      case SS_CONTROLLER_ARRIVAL_MAGIC: {
        if (entry.data.size() < sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
          return;
        }
        const auto *packet = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(entry.data.data());
        if (packet->controllerNumber < 0 ||
            static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
          return;
        }
        entry.controller_transition.controller_number = packet->controllerNumber;
        entry.controller_transition.attached = true;
        break;
      }
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5: {
        if (entry.data.size() < sizeof(NV_MOUSE_BUTTON_PACKET)) {
          return;
        }
        const auto *packet = reinterpret_cast<const NV_MOUSE_BUTTON_PACKET *>(entry.data.data());
        const auto button = util::endian::big(packet->button);
        if (button < BUTTON_LEFT || button > BUTTON_X2) {
          return;
        }
        entry.hold_button = button;
        entry.hold_transition = magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 ?
          hold_transition_e::BUTTON_DOWN :
          hold_transition_e::BUTTON_UP;
        entry.right_button_down = magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 && button == BUTTON_RIGHT;
        break;
      }
      default:
        break;
    }
  }

  // Requires input_queue_lock to be held.
  void record_projected_hold_transition(input_t &input, const queued_input_t &entry) {
    switch (entry.hold_transition) {
      case hold_transition_e::KEY_DOWN:
        if (is_shortcut_key(static_cast<short>(vk_from_kpid(entry.hold_key_kpid))) &&
            pending_shortcut_flags_locked(input) == input_t::SHORTCUT) {
          // Dispatch consumes client shortcut keys before creating a host hold,
          // but that prediction assumes the preceding modifier injections
          // succeed. Keep a conditional release obligation until dispatch
          // confirms consumption so a dropped key-up can still reconcile.
          input.projected_conditional_shortcut_keys.insert(entry.hold_key_kpid);
          input.projected_key_latest_seq[entry.hold_key_kpid] = entry.hold_transition_seq;
          break;
        }
        input.projected_conditional_shortcut_keys.erase(entry.hold_key_kpid);
        input.projected_held_keys.insert(entry.hold_key_kpid);
        input.projected_key_latest_seq[entry.hold_key_kpid] = entry.hold_transition_seq;
        break;
      case hold_transition_e::KEY_UP:
        input.projected_conditional_shortcut_keys.erase(entry.hold_key_kpid);
        input.projected_held_keys.erase(entry.hold_key_kpid);
        input.projected_key_latest_seq[entry.hold_key_kpid] = entry.hold_transition_seq;
        break;
      case hold_transition_e::BUTTON_DOWN:
        input.projected_held_buttons[entry.hold_button] = true;
        input.projected_button_latest_seq[entry.hold_button] = entry.hold_transition_seq;
        break;
      case hold_transition_e::BUTTON_UP:
        input.projected_held_buttons[entry.hold_button] = false;
        input.projected_button_latest_seq[entry.hold_button] = entry.hold_transition_seq;
        break;
      case hold_transition_e::NONE:
        break;
    }
  }

  // Requires input_queue_lock to be held.
  void record_projected_contact_transition(input_t &input, const std::vector<std::uint8_t> &input_data) {
    if (input_data.size() < sizeof(NV_INPUT_HEADER)) {
      return;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(input_data.data());
    const auto magic = util::endian::little(header->magic);
    if (magic == SS_TOUCH_MAGIC) {
      if (input_data.size() < sizeof(SS_TOUCH_PACKET)) {
        return;
      }
      const auto *packet = reinterpret_cast<const SS_TOUCH_PACKET *>(input_data.data());
      const auto pointer_id = util::endian::little(packet->pointerId);
      switch (packet->eventType) {
        case LI_TOUCH_EVENT_DOWN:
          if (input.projected_touch_contacts.size() < MAX_PROJECTED_TOUCH_CONTACTS) {
            input.projected_touch_contacts.insert(pointer_id);
          }
          break;
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
          input.projected_touch_contacts.erase(pointer_id);
          break;
        case LI_TOUCH_EVENT_CANCEL_ALL:
          input.projected_touch_contacts.clear();
          break;
        default:
          break;
      }
      return;
    }
    if (magic == SS_PEN_MAGIC) {
      if (input_data.size() < sizeof(SS_PEN_PACKET)) {
        return;
      }
      const auto *packet = reinterpret_cast<const SS_PEN_PACKET *>(input_data.data());
      if (packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
        input.projected_pen_contact = false;
        input.projected_pen_buttons = 0;
      } else if (packet->eventType == LI_TOUCH_EVENT_UP ||
                 packet->eventType == LI_TOUCH_EVENT_CANCEL ||
                 packet->eventType == LI_TOUCH_EVENT_HOVER_LEAVE) {
        input.projected_pen_contact = false;
        input.projected_pen_buttons = packet->penButtons;
      } else if (packet->eventType == LI_TOUCH_EVENT_BUTTON_ONLY) {
        input.projected_pen_contact =
          input.projected_pen_contact && platf::pen_event_retains_contact(packet->eventType);
        input.projected_pen_buttons = packet->penButtons;
      } else {
        input.projected_pen_contact = platf::pen_event_retains_contact(packet->eventType);
        input.projected_pen_buttons = packet->penButtons;
      }
      return;
    }
    if (magic == SS_CONTROLLER_TOUCH_MAGIC) {
      if (input_data.size() < sizeof(SS_CONTROLLER_TOUCH_PACKET)) {
        return;
      }
      const auto *packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data());
      if (packet->controllerNumber < 0 || static_cast<std::size_t>(packet->controllerNumber) >= MAX_GAMEPADS) {
        return;
      }
      apply_projected_controller_touch_transition_locked(input, packet->controllerNumber, packet);
    }
  }

  void apply_effective_touch_accepted_transition(
    std::unordered_set<std::uint32_t> &contacts,
    std::uint8_t event_type,
    std::uint32_t pointer_id
  ) {
    switch (event_type) {
      case LI_TOUCH_EVENT_HOVER:
      case LI_TOUCH_EVENT_DOWN:
      case LI_TOUCH_EVENT_MOVE:
        if (contacts.size() < MAX_ACCEPTED_TOUCH_CONTACTS) {
          contacts.insert(pointer_id);
        }
        break;
      case LI_TOUCH_EVENT_UP:
      case LI_TOUCH_EVENT_CANCEL:
      case LI_TOUCH_EVENT_HOVER_LEAVE:
        contacts.erase(pointer_id);
        break;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        contacts.clear();
        break;
      default:
        break;
    }
  }

  void effective_touch_accepted_contacts_locked(
    const input_t &input,
    std::unordered_set<std::uint32_t> &contacts
  ) {
    contacts = input.accepted_touch_contacts;
    if (input.has_in_flight_touch_packet) {
      apply_effective_touch_accepted_transition(
        contacts,
        input.in_flight_touch_event_type,
        input.in_flight_touch_pointer_id
      );
    }
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(NV_INPUT_HEADER)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) != SS_TOUCH_MAGIC ||
          queued.data.size() < sizeof(SS_TOUCH_PACKET)) {
        continue;
      }
      const auto *packet = reinterpret_cast<const SS_TOUCH_PACKET *>(queued.data.data());
      apply_effective_touch_accepted_transition(
        contacts,
        packet->eventType,
        util::endian::little(packet->pointerId)
      );
    }
  }

  void apply_effective_pen_accepted_transition(
    bool &contact,
    std::uint8_t &buttons,
    std::uint8_t event_type,
    std::uint8_t pen_buttons
  ) {
    if (event_type == LI_TOUCH_EVENT_CANCEL_ALL) {
      contact = false;
      buttons = 0;
      return;
    }
    if (event_type == LI_TOUCH_EVENT_BUTTON_ONLY) {
      contact = contact && platf::pen_event_retains_contact(event_type);
    } else {
      contact = platf::pen_event_retains_contact(event_type);
    }
    buttons = pen_buttons;
  }

  void effective_pen_accepted_state_locked(
    const input_t &input,
    bool &contact,
    std::uint8_t &buttons
  ) {
    contact = input.accepted_pen_contact;
    buttons = input.accepted_pen_buttons;
    if (input.has_in_flight_pen_packet) {
      apply_effective_pen_accepted_transition(
        contact,
        buttons,
        input.in_flight_pen_event_type,
        input.in_flight_pen_buttons
      );
    }
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(NV_INPUT_HEADER)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      if (util::endian::little(header->magic) != SS_PEN_MAGIC ||
          queued.data.size() < sizeof(SS_PEN_PACKET)) {
        continue;
      }
      const auto *packet = reinterpret_cast<const SS_PEN_PACKET *>(queued.data.data());
      apply_effective_pen_accepted_transition(
        contact,
        buttons,
        packet->eventType,
        packet->penButtons
      );
    }
  }

  bool touch_packet_changes_hold_locked(const input_t &input, const std::vector<std::uint8_t> &input_data) {
    if (input_data.size() < sizeof(SS_TOUCH_PACKET)) {
      return true;
    }
    const auto *packet = reinterpret_cast<const SS_TOUCH_PACKET *>(input_data.data());
    std::unordered_set<std::uint32_t> effective_accepted;
    effective_touch_accepted_contacts_locked(input, effective_accepted);
    if (packet->eventType == LI_TOUCH_EVENT_MOVE) {
      const auto pointer_id = util::endian::little(packet->pointerId);
      const bool projected = input.projected_touch_contacts.find(pointer_id) != input.projected_touch_contacts.end();
      const bool accepted = effective_accepted.find(pointer_id) != effective_accepted.end();
      return !(projected || accepted);
    }
    if (packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      return !input.projected_touch_contacts.empty() || !effective_accepted.empty();
    }
    if (packet->eventType == LI_TOUCH_EVENT_UP ||
        packet->eventType == LI_TOUCH_EVENT_CANCEL ||
        packet->eventType == LI_TOUCH_EVENT_HOVER_LEAVE) {
      const auto pointer_id = util::endian::little(packet->pointerId);
      const bool projected = input.projected_touch_contacts.find(pointer_id) != input.projected_touch_contacts.end();
      const bool accepted = effective_accepted.find(pointer_id) != effective_accepted.end();
      if (projected || accepted) {
        return true;
      }
      // A full state set may have omitted an active contact, so retain reconciliation.
      return input.projected_touch_contacts.size() >= MAX_PROJECTED_TOUCH_CONTACTS ||
             effective_accepted.size() >= MAX_ACCEPTED_TOUCH_CONTACTS;
    }
    return true;
  }

  bool pen_packet_changes_hold_locked(const input_t &input, const std::vector<std::uint8_t> &input_data) {
    if (input_data.size() < sizeof(SS_PEN_PACKET)) {
      return true;
    }
    const auto *packet = reinterpret_cast<const SS_PEN_PACKET *>(input_data.data());
    bool effective_contact = false;
    std::uint8_t effective_buttons = 0;
    effective_pen_accepted_state_locked(input, effective_contact, effective_buttons);
    if (packet->eventType == LI_TOUCH_EVENT_MOVE &&
        platf::pen_buttons_equal(packet->penButtons, input.projected_pen_buttons)) {
      return false;
    }
    if (packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
      return effective_contact ||
        !platf::pen_buttons_equal(effective_buttons, 0) ||
        input.projected_pen_contact ||
        !platf::pen_buttons_equal(input.projected_pen_buttons, 0);
    }
    if (packet->eventType == LI_TOUCH_EVENT_UP || packet->eventType == LI_TOUCH_EVENT_CANCEL) {
      return !platf::pen_buttons_equal(packet->penButtons, 0) ||
        effective_contact ||
        !platf::pen_buttons_equal(effective_buttons, 0) ||
        input.projected_pen_contact ||
        !platf::pen_buttons_equal(input.projected_pen_buttons, 0);
    }
    return true;
  }

  bool controller_packet_changes_hold(const controller_projection_t &projection, const std::vector<std::uint8_t> &input_data) {
    if (input_data.size() < sizeof(NV_INPUT_HEADER)) {
      return true;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(input_data.data());
    switch (util::endian::little(header->magic)) {
      case SS_CONTROLLER_ARRIVAL_MAGIC: {
        if (input_data.size() < sizeof(SS_CONTROLLER_ARRIVAL_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(input_data.data());
        if (packet->controllerNumber < 0 ||
            static_cast<std::size_t>(packet->controllerNumber) >= projection.attached.size()) {
          return true;
        }
        return !projection.attached[static_cast<std::size_t>(packet->controllerNumber)];
      }
      case MULTI_CONTROLLER_MAGIC_GEN5: {
        if (input_data.size() < sizeof(NV_MULTI_CONTROLLER_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(input_data.data());
        if (packet->controllerNumber < 0 ||
            static_cast<std::size_t>(packet->controllerNumber) >= projection.attached.size()) {
          return true;
        }
        const auto index = static_cast<std::size_t>(packet->controllerNumber);
        if ((packet->activeGamepadMask & (1u << index)) != 0) {
          // Active reports can update controller state even when already attached.
          return true;
        }
        // Inactive report is a no-op for an absent projected controller.
        return projection.attached[index];
      }
      case SS_CONTROLLER_TOUCH_MAGIC: {
        if (input_data.size() < sizeof(SS_CONTROLLER_TOUCH_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data());
        if (packet->controllerNumber < 0 ||
            static_cast<std::size_t>(packet->controllerNumber) >= projection.attached.size()) {
          return true;
        }
        // Touch events for an absent controller are ignored by dispatch.
        return projection.attached[static_cast<std::size_t>(packet->controllerNumber)];
      }
      default:
        return true;
    }
  }

  controller_transition_t admit_controller_transition(controller_projection_t &projection, int controller_number, bool attached) {
    controller_transition_t transition {};
    if (controller_number < 0 || static_cast<std::size_t>(controller_number) >= projection.attached.size()) {
      return transition;
    }
    transition.controller_number = controller_number;
    transition.attached = attached;
    transition.sequence = ++projection.next_sequence;
    projection.attached[static_cast<std::size_t>(controller_number)] = attached;
    projection.latest_sequence[static_cast<std::size_t>(controller_number)] = transition.sequence;
    return transition;
  }

  controller_transition_t replace_controller_transition(controller_transition_t existing, int controller_number, bool attached) {
    controller_transition_t transition {};
    transition.controller_number = controller_number;
    transition.attached = attached;
    if (transition.controller_number >= 0) {
      transition.sequence = existing.sequence;
    }
    return transition;
  }

  void batch_controller_transition(controller_transition_t &dest, const controller_transition_t &src) {
    if (src.controller_number >= 0) {
      dest = src;
    }
  }

  void complete_controller_transition(controller_projection_t &projection, const controller_transition_t &transition, bool actual_attached) {
    if (transition.controller_number < 0 ||
        static_cast<std::size_t>(transition.controller_number) >= projection.attached.size()) {
      return;
    }
    const auto index = static_cast<std::size_t>(transition.controller_number);
    if (projection.latest_sequence[index] != transition.sequence || transition.sequence == 0) {
      return;
    }
    projection.latest_sequence[index] = 0;
    projection.attached[index] = actual_attached;
  }

  void complete_projected_hold_transition(const std::shared_ptr<input_t> &input, const queued_input_t &entry) {
    switch (entry.hold_transition) {
      case hold_transition_e::KEY_DOWN:
      case hold_transition_e::KEY_UP: {
        std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
        auto latest = input->projected_key_latest_seq.find(entry.hold_key_kpid);
        if (latest == input->projected_key_latest_seq.end() || latest->second != entry.hold_transition_seq) {
          return;
        }
        input->projected_key_latest_seq.erase(latest);
        input->projected_conditional_shortcut_keys.erase(entry.hold_key_kpid);
        if (input->held_keys.find(entry.hold_key_kpid) != input->held_keys.end()) {
          input->projected_held_keys.insert(entry.hold_key_kpid);
        } else {
          input->projected_held_keys.erase(entry.hold_key_kpid);
        }
        return;
      }
      case hold_transition_e::BUTTON_DOWN:
      case hold_transition_e::BUTTON_UP: {
        if (entry.hold_button < BUTTON_LEFT || entry.hold_button > BUTTON_X2) {
          return;
        }
        std::scoped_lock lg(mouse_press_mutex, input->input_queue_lock);
        if (input->projected_button_latest_seq[entry.hold_button] != entry.hold_transition_seq) {
          return;
        }
        input->projected_button_latest_seq[entry.hold_button] = 0;
        input->projected_held_buttons[entry.hold_button] = input->held_buttons[entry.hold_button];
        return;
      }
      case hold_transition_e::NONE:
        return;
    }
  }

  int pending_shortcut_flags_locked(const input_t &input);

  // Requires input_queue_lock to be held.
  bool dropped_packet_changes_hold_locked(const input_t &input, const std::vector<uint8_t> &input_data) {
    if (input_data.size() < sizeof(NV_INPUT_HEADER)) {
      return true;
    }
    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(input_data.data());
    const auto magic = util::endian::little(header->magic);
    switch (magic) {
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC: {
        if (input_data.size() < sizeof(NV_KEYBOARD_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const NV_KEYBOARD_PACKET *>(input_data.data());
        const auto keyCode = packet->keyCode & 0x00FF;
        if (magic == KEY_DOWN_EVENT_MAGIC &&
            is_shortcut_key(static_cast<short>(keyCode)) &&
            pending_shortcut_flags_locked(input) == input_t::SHORTCUT) {
          // Dispatch consumes client shortcuts before establishing a host hold.
          // Modifier state includes admitted queued/in-flight modifier transitions.
          return false;
        }
        const auto client_kpid = make_kpid(keyCode, packet->flags);
        if (magic == KEY_UP_EVENT_MAGIC &&
            input.projected_conditional_shortcut_keys.find(client_kpid) !=
              input.projected_conditional_shortcut_keys.end()) {
          // The predicted-consumed shortcut down may have been dispatched as an
          // ordinary hold if its modifier injection failed; reconcile instead
          // of treating the release as a no-op.
          return true;
        }
        const bool projected_held = input.projected_held_keys.find(client_kpid) != input.projected_held_keys.end();
        return magic == KEY_DOWN_EVENT_MAGIC ? !projected_held : projected_held;
      }
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5: {
        if (input_data.size() < sizeof(NV_MOUSE_BUTTON_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const NV_MOUSE_BUTTON_PACKET *>(input_data.data());
        const auto button = util::endian::big(packet->button);
        if (button < BUTTON_LEFT || button > BUTTON_X2) {
          return true;
        }
        const bool projected_held = input.projected_held_buttons[button];
        return magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 ? !projected_held : projected_held;
      }
      case SS_TOUCH_MAGIC:
        return touch_packet_changes_hold_locked(input, input_data);
      case SS_PEN_MAGIC:
        return pen_packet_changes_hold_locked(input, input_data);
      case SS_CONTROLLER_ARRIVAL_MAGIC:
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return controller_packet_changes_hold(input.controller_projection, input_data);
      case SS_CONTROLLER_TOUCH_MAGIC: {
        if (input_data.size() < sizeof(SS_CONTROLLER_TOUCH_PACKET)) {
          return true;
        }
        const auto *packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data());
        if (packet->controllerNumber < 0 ||
            packet->controllerNumber >= MAX_GAMEPADS ||
            !input.controller_projection.attached[packet->controllerNumber]) {
          return false;
        }
        const auto controller = static_cast<std::size_t>(packet->controllerNumber);
        const auto prefix = static_cast<std::uint64_t>(packet->controllerNumber) << 32;
        const auto pointer_id = util::endian::little(packet->pointerId);
        const auto key = prefix | pointer_id;
        const bool projected = input.projected_controller_touch_contacts.find(key) != input.projected_controller_touch_contacts.end();
        const bool projection_full = input.projected_controller_touch_contacts.size() >= MAX_PROJECTED_CONTROLLER_TOUCH_CONTACTS;
        if (packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL) {
          if (projection_full) {
            return true;
          }
          for (const auto &contact_key : input.projected_controller_touch_contacts) {
            if ((contact_key & 0xFFFFFFFF00000000ULL) == prefix) {
              return true;
            }
          }
          return false;
        }
        if (input.controller_touch_pressure_snapshot[controller]) {
          const bool active_after = from_clamped_netfloat(packet->pressure, 0.0f, 1.0f) > 0.5f;
          if (active_after != projected) {
            return true;
          }
          return !projected && projection_full;
        }
        switch (packet->eventType) {
          case LI_TOUCH_EVENT_UP:
          case LI_TOUCH_EVENT_CANCEL:
          case LI_TOUCH_EVENT_MOVE:
            return projected || projection_full;
          default:
            return true;
        }
      }
      default:
        return true;
    }
  }

  // Requires input_queue_lock to be held.
  bool has_queued_key_release_locked(const input_t &input, key_press_id_t backend_kpid) {
    for (const auto &queued : input.input_queue) {
      if (queued.has_released_key && queued.released_key_kpid == backend_kpid) {
        return true;
      }
    }
    return false;
  }

  // Requires input_queue_lock to be held.
  bool has_queued_back_release_locked(const input_t &input, int controller) {
    for (const auto &queued : input.input_queue) {
      if (queued.released_back_controller >= 0 && queued.released_back_controller == controller) {
        return true;
      }
    }
    return false;
  }

  // Requires input_queue_lock to be held.
  std::optional<std::uint64_t> queued_right_button_down_motion_marker_locked(const input_t &input) {
    for (const auto &queued : input.input_queue) {
      if (queued.right_button_down) {
        return queued.pointer_motion_marker;
      }
    }
    return std::nullopt;
  }

  /**
   * @brief Update flags for keyboard shortcut combo's
   */
  inline void update_shortcutFlags(int *flags, short keyCode, bool release) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
        if (release) {
          *flags &= ~input_t::SHIFT;
        } else {
          *flags |= input_t::SHIFT;
        }
        break;
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
        if (release) {
          *flags &= ~input_t::CTRL;
        } else {
          *flags |= input_t::CTRL;
        }
        break;
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        if (release) {
          *flags &= ~input_t::ALT;
        } else {
          *flags |= input_t::ALT;
        }
        break;
    }
  }

  inline int shortcut_flag_for_key(uint16_t keyCode) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
        return input_t::SHIFT;
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
        return input_t::CTRL;
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        return input_t::ALT;
      default:
        return 0;
    }
  }

  // Requires input_queue_lock to be held.
  int pending_shortcut_flags_locked(const input_t &input) {
    int flags = input.shortcutFlags;
    std::unordered_set<key_press_id_t> held_modifier_keys;
    int modifier_counts[3] {};
    auto modifier_index = [](int flag) {
      switch (flag) {
        case input_t::SHIFT:
          return 0;
        case input_t::CTRL:
          return 1;
        case input_t::ALT:
          return 2;
        default:
          return -1;
      }
    };
    auto add_held_modifier = [&](key_press_id_t client_kpid, uint16_t host_key) {
      const int index = modifier_index(shortcut_flag_for_key(host_key));
      if (index >= 0 && held_modifier_keys.insert(client_kpid).second) {
        ++modifier_counts[index];
      }
    };
    for (const auto &[client_kpid, hold] : input.held_keys) {
      add_held_modifier(client_kpid, vk_from_kpid(hold.host_kpid));
    }
    for (const auto &queued : input.input_queue) {
      if (queued.data.size() < sizeof(NV_KEYBOARD_PACKET)) {
        continue;
      }
      const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data.data());
      const auto magic = util::endian::little(header->magic);
      if (magic != KEY_DOWN_EVENT_MAGIC && magic != KEY_UP_EVENT_MAGIC) {
        continue;
      }
      const auto *packet = reinterpret_cast<const NV_KEYBOARD_PACKET *>(queued.data.data());
      const auto keyCode = packet->keyCode & 0x00FF;
      if (magic == KEY_DOWN_EVENT_MAGIC &&
          flags == input_t::SHORTCUT &&
          is_shortcut_key(static_cast<short>(keyCode))) {
        // Keyboard dispatch consumes client shortcuts before creating host holds.
        continue;
      }
      const auto host_key = static_cast<uint16_t>(map_keycode(static_cast<short>(keyCode)));
      const int index = modifier_index(shortcut_flag_for_key(host_key));
      if (index < 0) {
        continue;
      }
      const auto client_kpid = make_kpid(keyCode, packet->flags);
      if (magic == KEY_UP_EVENT_MAGIC) {
        if (held_modifier_keys.erase(client_kpid) == 0) {
          continue;
        }
        if (--modifier_counts[index] == 0) {
          update_shortcutFlags(&flags, host_key, true);
        }
      } else {
        if (!held_modifier_keys.insert(client_kpid).second) {
          continue;
        }
        ++modifier_counts[index];
        update_shortcutFlags(&flags, host_key, false);
      }
    }
    return flags;
  }

  bool is_modifier(uint16_t keyCode) {
    switch (keyCode) {
      case VKEY_SHIFT:
      case VKEY_LSHIFT:
      case VKEY_RSHIFT:
      case VKEY_CONTROL:
      case VKEY_LCONTROL:
      case VKEY_RCONTROL:
      case VKEY_MENU:
      case VKEY_LMENU:
      case VKEY_RMENU:
        return true;
      default:
        return false;
    }
  }

  // Requires key_press_mutex to be held.
  bool modifier_held_locked(uint16_t modcode, uint8_t flags) {
    const auto backend_key = platf::keyboard_key_identity(modcode, flags);
    if (!backend_key) {
      return false;
    }
    const auto backend_kpid = make_kpid(*backend_key, platf::keyboard_ownership_flags(modcode, flags));
    auto it = key_press.find(backend_kpid);
    if (it == key_press.end()) {
      return false;
    }
    const auto current_desktop = platf::input_desktop_identity();
    const bool active_on_desktop = desktop_active_count(it->second.desktop_active_counts, current_desktop) > 0;
    auto pending_it = it->second.desktop_effective_pending_counts.find(current_desktop);
    const bool pending_on_desktop = pending_it != it->second.desktop_effective_pending_counts.end() && pending_it->second > 0;
    return active_on_desktop || pending_on_desktop;
  }

  // Requires key_press_mutex to be held.
  bool send_key_and_modifiers_locked(uint16_t host_key, bool release, uint8_t flags, uint8_t synthetic_modifiers, std::uint64_t expected_desktop, std::uint64_t *used_desktop = nullptr) {
    bool sent_shift = false;
    bool sent_ctrl = false;
    bool sent_alt = false;
    if (!release) {
      // Press synthetic modifiers only when no session already owns that backend
      // modifier identity, so the matching temporary release cannot clear another
      // session's shared hold (including generic vs left/right normalization).
      if ((synthetic_modifiers & MODIFIER_SHIFT) && !modifier_held_locked(VKEY_SHIFT, flags)) {
        sent_shift = platf_input.get() && platf::keyboard_update(platf_input, VKEY_SHIFT, false, flags, expected_desktop);
      }
      if ((synthetic_modifiers & MODIFIER_CTRL) && !modifier_held_locked(VKEY_CONTROL, flags)) {
        sent_ctrl = platf_input.get() && platf::keyboard_update(platf_input, VKEY_CONTROL, false, flags, expected_desktop);
      }
      if ((synthetic_modifiers & MODIFIER_ALT) && !modifier_held_locked(VKEY_MENU, flags)) {
        sent_alt = platf_input.get() && platf::keyboard_update(platf_input, VKEY_MENU, false, flags, expected_desktop);
      }
    }

    const bool delivered = platf_input.get() && platf::keyboard_update(platf_input, host_key, release, flags, expected_desktop, used_desktop);

    if (!release) {
      // Raise any synthetic modifier keys we pressed, including rollback on main failure.
      if (sent_shift) {
        platf::keyboard_update(platf_input, VKEY_SHIFT, true, flags, expected_desktop);
      }
      if (sent_ctrl) {
        platf::keyboard_update(platf_input, VKEY_CONTROL, true, flags, expected_desktop);
      }
      if (sent_alt) {
        platf::keyboard_update(platf_input, VKEY_MENU, true, flags, expected_desktop);
      }
    }
    return delivered;
  }

  bool send_key_and_modifiers(uint16_t host_key, bool release, uint8_t flags, uint8_t synthetic_modifiers, std::uint64_t expected_desktop, std::uint64_t *used_desktop = nullptr) {
    std::lock_guard<std::mutex> lg(key_press_mutex);
    return send_key_and_modifiers_locked(host_key, release, flags, synthetic_modifiers, expected_desktop, used_desktop);
  }

  void repeat_key(std::shared_ptr<input_t> owner, std::uint64_t generation, key_press_id_t client_kpid, key_press_id_t host_kpid, key_press_id_t backend_kpid) {
    std::scoped_lock lg(key_press_mutex, owner->input_queue_lock);

    if (key_press_repeat_owner != owner.get() ||
        key_press_repeat_generation != generation ||
        key_press_repeat_client_kpid != client_kpid) {
      // A superseded repeat callback must not emit, reschedule, or touch the
      // current owner's timer tracking.
      return;
    }

    // This callback has been dequeued; clear its handle until it reschedules itself.
    key_press_repeat_id = 0;

    // If the backend key no longer has an active hold, stop repeating.
    auto it = key_press.find(backend_kpid);
    if (it == key_press.end() || it->second.active_count == 0) {
      clear_key_repeat_tracking();
      return;
    }

    const bool release_pending = has_queued_key_release_locked(*owner, backend_kpid);
    std::uint64_t repeat_desktop = it->second.desktop_identity;
    auto hold_it = owner->held_keys.find(client_kpid);
    if (hold_it != owner->held_keys.end()) {
      repeat_desktop = hold_it->second.desktop_identity;
    }
    bool desktop_allows_repeat = true;
#ifdef _WIN32
    const auto current_desktop = platf::input_desktop_identity();
    desktop_allows_repeat = repeat_desktop != 0 && current_desktop == repeat_desktop;
#else
    (void) repeat_desktop;
#endif
    if (!owner->reconcile_pending && !release_pending && desktop_allows_repeat) {
      const auto synthetic_modifiers = key_press_repeat_synthetic_modifiers;
      send_key_and_modifiers_locked(
        vk_from_kpid(host_kpid),
        false,
        flags_from_kpid(host_kpid),
        synthetic_modifiers,
        repeat_desktop,
        nullptr
      );
    }

    // Keep the repeat timer alive even when a queued release defers this tick;
    // drain will cancel the repeat once that release is processed.
    key_press_repeat_id = task_pool.pushDelayed(
      repeat_key,
      config::input.key_repeat_period,
      owner,
      generation,
      client_kpid,
      host_kpid,
      backend_kpid
    ).task_id;
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_KEYBOARD_PACKET packet) {
    if (!config::input.keyboard) {
      return;
    }

    auto release = util::endian::little(packet->header.magic) == KEY_UP_EVENT_MAGIC;
    auto keyCode = packet->keyCode & 0x00FF;
    const auto client_kpid = make_kpid(keyCode, packet->flags);
    const auto host_key = static_cast<uint16_t>(map_keycode(static_cast<short>(keyCode)));
    const auto host_kpid = make_kpid(host_key, packet->flags);

    if (!release) {
      if (input->held_keys.find(client_kpid) != input->held_keys.end()) {
        // Already pressed down key for this session
        return;
      }

      // A shortcut combo consumes the key before any shared or reclaimed hold is recorded.
      // Use the incoming client key code; the mapped host key may be unmapped by the backend.
      if (input->shortcutFlags == input_t::SHORTCUT && apply_shortcut(static_cast<short>(keyCode)) > 0) {
        return;
      }
    }

    const auto backend_key = platf::keyboard_key_identity(host_key, packet->flags);
    if (!backend_key) {
      return;
    }
    const auto ownership_flags = platf::keyboard_ownership_flags(host_key, packet->flags);
    const auto backend_kpid = make_kpid(*backend_key, ownership_flags);

    // Set synthetic modifier flags if the keyboard packet is requesting modifier
    // keys that are not current pressed.
    uint8_t synthetic_modifiers = 0;
    if (!release && !is_modifier(host_key)) {
      if (!(input->shortcutFlags & input_t::SHIFT) && (packet->modifiers & MODIFIER_SHIFT)) {
        synthetic_modifiers |= MODIFIER_SHIFT;
      }
      if (!(input->shortcutFlags & input_t::CTRL) && (packet->modifiers & MODIFIER_CTRL)) {
        synthetic_modifiers |= MODIFIER_CTRL;
      }
      if (!(input->shortcutFlags & input_t::ALT) && (packet->modifiers & MODIFIER_ALT)) {
        synthetic_modifiers |= MODIFIER_ALT;
      }
    }

    if (!release) {
      enum class key_press_action_e {
        RECLAIMED_PENDING,
        SHARED_ACTIVE,
        SHARED_ACTIVE_FRESH_DOWN,
        RESUMED_AFTER_PENDING,
        FRESH_DOWN,
      };
      auto action = key_press_action_e::FRESH_DOWN;
      std::uint64_t action_desktop = 0;
      std::uint64_t expected_desktop = 0;
      bool same_session_alias = false;

      {
        std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
        const auto current_desktop = platf::input_desktop_identity();
        expected_desktop = current_desktop;
        auto local_pending = input->pending_key_releases.find(key_release_key(client_kpid, current_desktop));
        if (local_pending != input->pending_key_releases.end() &&
            local_pending->second.backend_kpid != backend_kpid) {
          local_pending = input->pending_key_releases.end();
        }
        if (local_pending == input->pending_key_releases.end()) {
          local_pending = std::find_if(
            input->pending_key_releases.begin(),
            input->pending_key_releases.end(),
            [backend_kpid, current_desktop](const auto &entry) {
              return entry.second.backend_kpid == backend_kpid &&
                entry.second.desktop_identity == current_desktop;
            }
          );
        }
        const bool has_local_pending = local_pending != input->pending_key_releases.end();
        const auto local_pending_epoch = has_local_pending ? local_pending->second.epoch : 0;

        auto erase_local_backend_pending = [&]() {
          for (auto it = input->pending_key_releases.begin(); it != input->pending_key_releases.end();) {
            if (it->second.backend_kpid == backend_kpid &&
                it->second.desktop_identity == current_desktop) {
              it = input->pending_key_releases.erase(it);
            } else {
              ++it;
            }
          }
        };

        auto state_it = key_press.find(backend_kpid);
        const bool state_active = state_it != key_press.end() && state_it->second.active_count > 0;
        const bool state_pending = state_it != key_press.end() && state_it->second.pending_release_count > 0;

        if (has_local_pending && state_pending &&
            desktop_active_count(state_it->second.desktop_active_counts, current_desktop) == 0 &&
            key_epoch_for(state_it->second, current_desktop) == local_pending_epoch) {
          const auto saved_desktop = current_desktop;
          const bool same_known_desktop = saved_desktop != 0;
          if (!same_known_desktop) {
            action = key_press_action_e::RESUMED_AFTER_PENDING;
          } else {
            action_desktop = saved_desktop;
            const auto pending = local_pending->second;
            bump_key_epoch(state_it->second, saved_desktop);
            remove_key_pending_ownership(state_it->second, pending);
            if (state_it->second.active_count == 0) {
              state_it->second.desktop_active_counts.clear();
            }
            ++state_it->second.active_count;
            increment_desktop_active(state_it->second.desktop_active_counts, saved_desktop);
            input->pending_key_releases.erase(local_pending);
            action = key_press_action_e::RECLAIMED_PENDING;
          }
        } else if (state_active) {
          const bool same_desktop_active =
            desktop_active_count(state_it->second.desktop_active_counts, current_desktop) > 0;
          if (!same_desktop_active) {
            action = key_press_action_e::SHARED_ACTIVE_FRESH_DOWN;
          } else {
            action_desktop = current_desktop;
            ++state_it->second.active_count;
            increment_desktop_active(state_it->second.desktop_active_counts, current_desktop);
            same_session_alias = std::any_of(
              input->held_keys.begin(),
              input->held_keys.end(),
              [backend_kpid](const auto &entry) {
                return entry.second.backend_kpid == backend_kpid;
              }
            );
            action = key_press_action_e::SHARED_ACTIVE;
          }
        } else if (state_pending) {
          // Keep pending-release cleanup intact until the replacement keydown succeeds.
          action = key_press_action_e::RESUMED_AFTER_PENDING;
        } else {
          erase_local_backend_pending();
          action = key_press_action_e::FRESH_DOWN;
        }
      }

      if (action == key_press_action_e::RECLAIMED_PENDING) {
        input->held_keys[client_kpid] = key_hold_t {host_kpid, backend_kpid, action_desktop};
        input->held_key_synthetic_modifiers[client_kpid] = synthetic_modifiers;
        schedule_key_repeat(input, client_kpid, host_kpid, backend_kpid, synthetic_modifiers);
        update_shortcutFlags(&input->shortcutFlags, host_key, false);
        return;
      }

      if (action == key_press_action_e::SHARED_ACTIVE) {
        // Another session already holds this backend key; share ownership without
        // resending keydown or taking repeat ownership from the existing holder.
        // A new same-session alias does hand repeat ownership to the new alias.
        input->held_keys[client_kpid] = key_hold_t {host_kpid, backend_kpid, action_desktop};
        input->held_key_synthetic_modifiers[client_kpid] = synthetic_modifiers;
        if (same_session_alias) {
          schedule_key_repeat(input, client_kpid, host_kpid, backend_kpid, synthetic_modifiers);
        }
        update_shortcutFlags(&input->shortcutFlags, host_key, false);
        return;
      }

      std::uint64_t used_desktop = 0;
      if (!send_key_and_modifiers(host_key, false, packet->flags, synthetic_modifiers, expected_desktop, &used_desktop)) {
        // Rejected replacement keydown: preserve the previous pending cleanup
        // and do not record ownership for the rejected press.
        if (action == key_press_action_e::RESUMED_AFTER_PENDING) {
          schedule_release_retry(input);
        }
        return;
      }

      const auto down_desktop = used_desktop;
      {
        std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
        auto &state = key_press[backend_kpid];
        std::size_t removed_pending = 0;
        for (auto it = input->pending_key_releases.begin(); it != input->pending_key_releases.end();) {
          if (it->second.backend_kpid != backend_kpid) {
            ++it;
            continue;
          }
          if (it->second.desktop_identity == down_desktop) {
            decrement_desktop_pending(state.desktop_pending_counts, down_desktop);
            it = input->pending_key_releases.erase(it);
            ++removed_pending;
          } else {
            ++it;
          }
        }
        bump_key_epoch(state, down_desktop);
        if (action == key_press_action_e::SHARED_ACTIVE_FRESH_DOWN || state.active_count > 0) {
          ++state.active_count;
          increment_desktop_active(state.desktop_active_counts, down_desktop);
        } else {
          state.active_count = 1;
          state.desktop_active_counts.clear();
          increment_desktop_active(state.desktop_active_counts, down_desktop);
        }
        if (removed_pending <= state.pending_release_count) {
          state.pending_release_count -= removed_pending;
        } else {
          state.pending_release_count = 0;
        }

        state.desktop_identity = down_desktop;
      }

      schedule_key_repeat(input, client_kpid, host_kpid, backend_kpid, synthetic_modifiers);
      input->held_keys[client_kpid] = key_hold_t {host_kpid, backend_kpid, down_desktop};
      input->held_key_synthetic_modifiers[client_kpid] = synthetic_modifiers;
      update_shortcutFlags(&input->shortcutFlags, host_key, false);
    } else {
      auto held_it = input->held_keys.find(client_kpid);
      if (held_it == input->held_keys.end()) {
        // Already released for this session
        return;
      }

      const auto released = held_it->second;
      input->held_keys.erase(held_it);

      const auto released_host_key = vk_from_kpid(released.host_kpid);
      const int released_shortcut_flag = shortcut_flag_for_key(released_host_key);
      bool another_same_modifier_held = false;
      if (released_shortcut_flag != 0) {
        for (const auto &[other_client_kpid, other_hold] : input->held_keys) {
          if (shortcut_flag_for_key(vk_from_kpid(other_hold.host_kpid)) == released_shortcut_flag) {
            another_same_modifier_held = true;
            break;
          }
        }
      }

      key_press_id_t alias_client_kpid = 0;
      key_hold_t alias_hold {};
      bool has_alias_hold = false;
      for (const auto &[other_client_kpid, other_hold] : input->held_keys) {
        if (other_hold.backend_kpid == released.backend_kpid) {
          alias_client_kpid = other_client_kpid;
          alias_hold = other_hold;
          has_alias_hold = true;
          break;
        }
      }

      bool cancel_repeat_if_unheld = false;
      if (key_repeat_owned_by(input.get(), client_kpid)) {
        if (has_alias_hold) {
          const auto modifier_it = input->held_key_synthetic_modifiers.find(alias_client_kpid);
          const std::uint8_t alias_synthetic_modifiers =
            modifier_it != input->held_key_synthetic_modifiers.end() ? modifier_it->second : 0;
          schedule_key_repeat(
            input,
            alias_client_kpid,
            alias_hold.host_kpid,
            alias_hold.backend_kpid,
            alias_synthetic_modifiers
          );
        } else {
          cancel_repeat_if_unheld = true;
        }
      }
      input->held_key_synthetic_modifiers.erase(client_kpid);

      bool needs_release_attempt = false;
      std::uint64_t release_desktop = 0;
      {
        std::scoped_lock lg(key_press_mutex, input->input_queue_lock);
        auto sit = key_press.find(released.backend_kpid);
        if (sit != key_press.end() && sit->second.active_count > 0) {
          --sit->second.active_count;
          decrement_desktop_active(sit->second.desktop_active_counts, released.desktop_identity);
          if (desktop_active_count(sit->second.desktop_active_counts, released.desktop_identity) == 0) {
            const auto key = key_release_key(client_kpid, released.desktop_identity);
            const auto epoch = key_epoch_for(sit->second, released.desktop_identity);
            auto existing = input->pending_key_releases.find(key);
            if (existing != input->pending_key_releases.end() && existing->second.epoch != epoch) {
              const auto obsolete = existing->second;
              input->pending_key_releases.erase(existing);
              remove_key_pending_ownership(sit->second, obsolete);
              existing = input->pending_key_releases.end();
            }
            if (existing == input->pending_key_releases.end()) {
              pending_key_release_t pending {
                released.host_kpid,
                released.backend_kpid,
                epoch,
                released.desktop_identity,
              };
              add_key_pending_ownership(sit->second, pending);
              input->pending_key_releases[key] = pending;
            }
            needs_release_attempt = true;
            release_desktop = released.desktop_identity;
          }
        }
      }
      if (cancel_repeat_if_unheld) {
        cancel_key_repeat();
      }

      if (needs_release_attempt && !attempt_key_release(input, client_kpid, release_desktop)) {
        schedule_release_retry(input);
      }
      if (!another_same_modifier_held) {
        update_shortcutFlags(&input->shortcutFlags, released_host_key, true);
      }
    }
  }

  /**
   * @brief Called to pass a vertical scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PNV_SCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    if (config::input.high_resolution_scrolling) {
      platf::scroll(platf_input, util::endian::big(packet->scrollAmt1));
    } else {
      input->accumulated_vscroll_delta += util::endian::big(packet->scrollAmt1);
      auto full_ticks = input->accumulated_vscroll_delta / WHEEL_DELTA;
      if (full_ticks) {
        // Send any full ticks that have accumulated and store the rest
        platf::scroll(platf_input, full_ticks * WHEEL_DELTA);
        input->accumulated_vscroll_delta -= full_ticks * WHEEL_DELTA;
      }
    }
  }

  /**
   * @brief Called to pass a horizontal scroll message the platform backend.
   * @param input The input context pointer.
   * @param packet The scroll packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_HSCROLL_PACKET packet) {
    if (!config::input.mouse) {
      return;
    }

    if (config::input.high_resolution_scrolling) {
      platf::hscroll(platf_input, util::endian::big(packet->scrollAmount));
    } else {
      input->accumulated_hscroll_delta += util::endian::big(packet->scrollAmount);
      auto full_ticks = input->accumulated_hscroll_delta / WHEEL_DELTA;
      if (full_ticks) {
        // Send any full ticks that have accumulated and store the rest
        platf::hscroll(platf_input, full_ticks * WHEEL_DELTA);
        input->accumulated_hscroll_delta -= full_ticks * WHEEL_DELTA;
      }
    }
  }

  void passthrough(PNV_UNICODE_PACKET packet) {
    if (!config::input.keyboard) {
      return;
    }

    auto size = util::endian::big(packet->header.size) - sizeof(packet->header.magic);
    platf::unicode(platf_input, packet->text, size);
  }

  /**
   * @brief Called to pass a controller arrival message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller arrival packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_ARRIVAL_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    if (input->gamepads[packet->controllerNumber].id >= 0) {
      BOOST_LOG(warning) << "ControllerNumber already allocated ["sv << packet->controllerNumber << ']';
      return;
    }

    platf::gamepad_arrival_t arrival {
      packet->type,
      util::endian::little(packet->capabilities),
      util::endian::little(packet->supportedButtonFlags),
    };

    auto id = alloc_id(gamepadMask);
    if (id < 0) {
      return;
    }

    // Mark the ordinary allocation in flight so lifecycle collection sees it and
    // active reports do not queue duplicate attach work.
    bool allow_alloc = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      allow_alloc = !input->teardown;
      if (allow_alloc) {
        input->controller_attach_in_flight[packet->controllerNumber] = true;
      }
    }
    if (!allow_alloc) {
      free_id(gamepadMask, id);
      return;
    }

    // Allocate a new gamepad
    if (alloc_gamepad_failed(*input, {id, packet->controllerNumber}, arrival, input->feedback_queue)) {
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->controller_attach_in_flight[packet->controllerNumber] = false;
      }
      free_id(gamepadMask, id);
      return;
    }

    const bool touch_supported = controller_touch_supported_for_input(*input, id);
    const std::int64_t touch_max_pointer = controller_touch_max_pointer_for_input(*input, id);
    const std::uint32_t touch_event_mask = controller_touch_event_mask_for_input(*input, id);
    const bool touch_pressure = controller_touch_uses_pressure_for_input(*input, id);
    bool abort_alloc = false;
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->controller_attach_in_flight[packet->controllerNumber] = false;
      abort_alloc = input->teardown || input->pending_controller[packet->controllerNumber].detach;
      if (!abort_alloc) {
        input->gamepads[packet->controllerNumber].id = id;
        set_controller_attached_locked(*input, packet->controllerNumber, true);
        input->controller_touch_supported_snapshot[packet->controllerNumber] = touch_supported;
        input->controller_touch_max_pointer_snapshot[packet->controllerNumber] = touch_max_pointer;
        input->controller_touch_event_mask_snapshot[packet->controllerNumber] = touch_event_mask;
        input->controller_touch_pressure_snapshot[packet->controllerNumber] = touch_pressure;
        // A lifecycle report recorded while this allocation was in flight is
        // satisfied by the published gamepad.
        input->pending_controller[packet->controllerNumber].attach = false;
        input->pending_controller[packet->controllerNumber].has_arrival = false;
      }
    }
    if (abort_alloc) {
      if (platf_input.get()) {
        free_gamepad(platf_input, id);
      } else {
        free_id(gamepadMask, id);
      }
    }
  }

  /**
   * @brief Called to pass a touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_TOUCH_PACKET packet) {
    if (!config::input.mouse || !input->client_context) {
      return;
    }

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, from_clamped_netfloat(packet->x, 0.0f, 1.0f), from_clamped_netfloat(packet->y, 0.0f, 1.0f));
    if (!coords) {
      sync_failed_touch_delivery(input, util::endian::little(packet->pointerId), packet->eventType);
      return;
    }

    auto abs_port = platform_display_port(input->touch_port);

    // Renormalize the coordinates against the streamed display (see platform_display_port())
    coords->first /= abs_port.width;
    coords->second /= abs_port.height;

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Scale the contact area into host pixels with the same per-axis ratios as the coordinates
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f),
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f)},
      rotation,
      client_contact_area_scalar(input->touch_port)
    );

    platf::touch_input_t touch {
      packet->eventType,
      rotation,
      util::endian::little(packet->pointerId),
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    bool backend_cancelled_all = false;
    const bool delivered = platf::touch_update(input->client_context.get(), abs_port, touch, &backend_cancelled_all);
    if (delivered) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      record_accepted_touch_event_locked(*input, touch.eventType, touch.pointerId, backend_cancelled_all);
    } else {
      if (backend_cancelled_all) {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->accepted_touch_contacts.clear();
        input->accepted_touch_active_contacts.clear();
        sync_projected_touch_after_backend_cancel_locked(*input, false, touch.eventType, touch.pointerId);
      }
      sync_failed_touch_delivery(input, touch.pointerId, touch.eventType);
    }
  }

  /**
   * @brief Called to pass a pen message to the platform backend.
   * @param input The input context pointer.
   * @param packet The pen packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_PEN_PACKET packet) {
    if (!config::input.mouse || !input->client_context) {
      return;
    }

    auto sync_failed_pen_delivery = [&](std::uint8_t event_type, std::uint8_t requested_buttons, std::uint8_t effective_buttons, bool attempted_release) {
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        if (!has_queued_pen_packet_locked(*input)) {
          input->projected_pen_contact = false;
          input->projected_pen_buttons = effective_buttons;
        }
      }
      const bool pen_button_release =
        platf::pen_button_released(effective_buttons, requested_buttons);
      const bool terminal_event = event_type == LI_TOUCH_EVENT_UP ||
        event_type == LI_TOUCH_EVENT_CANCEL ||
        event_type == LI_TOUCH_EVENT_CANCEL_ALL ||
        pen_button_release ||
        attempted_release;
      if (terminal_event) {
        {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          input->pen_cancel_pending = true;
          discard_queued_contact_input_locked(*input, false, true);
        }
        schedule_contact_cancel_retry(input);
      }
    };

    auto accepted_pen_buttons_snapshot = [&]() {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      return input->accepted_pen_buttons;
    };

    // Convert the client normalized coordinates to touchport coordinates
    auto coords = client_to_touchport(input, from_clamped_netfloat(packet->x, 0.0f, 1.0f), from_clamped_netfloat(packet->y, 0.0f, 1.0f));
    if (!coords) {
      sync_failed_pen_delivery(packet->eventType, packet->penButtons, accepted_pen_buttons_snapshot(), false);
      return;
    }

    auto abs_port = platform_display_port(input->touch_port);

    // Renormalize the coordinates against the streamed display (see platform_display_port())
    coords->first /= abs_port.width;
    coords->second /= abs_port.height;

    // Normalize rotation value to 0-359 degree range
    auto rotation = util::endian::little(packet->rotation);
    if (rotation != LI_ROT_UNKNOWN) {
      rotation %= 360;
    }

    // Scale the contact area into host pixels with the same per-axis ratios as the coordinates
    auto contact_area = scale_client_contact_area(
      {from_clamped_netfloat(packet->contactAreaMajor, 0.0f, 1.0f),
       from_clamped_netfloat(packet->contactAreaMinor, 0.0f, 1.0f)},
      rotation,
      client_contact_area_scalar(input->touch_port)
    );

    platf::pen_input_t pen {
      packet->eventType,
      packet->toolType,
      packet->penButtons,
      packet->tilt,
      rotation,
      coords->first,
      coords->second,
      from_clamped_netfloat(packet->pressureOrDistance, 0.0f, 1.0f),
      contact_area.first,
      contact_area.second,
    };

    const std::uint8_t previously_accepted_pen_buttons = accepted_pen_buttons_snapshot();
    bool completed_cancellation = false;
    bool attempted_contact_release = false;
    const bool delivered = platf::pen_update(input->client_context.get(), abs_port, pen, &completed_cancellation, &attempted_contact_release);
    const std::uint8_t effective_accepted_pen_buttons =
      completed_cancellation ? 0 : previously_accepted_pen_buttons;
    if (completed_cancellation || delivered) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (completed_cancellation) {
        input->accepted_pen_buttons = 0;
        input->accepted_pen_contact = false;
      }
      if (delivered) {
        input->accepted_pen_buttons = pen.eventType == LI_TOUCH_EVENT_CANCEL_ALL ? 0 : pen.penButtons;
        if (pen.eventType == LI_TOUCH_EVENT_BUTTON_ONLY) {
          input->accepted_pen_contact =
            input->accepted_pen_contact && platf::pen_event_retains_contact(pen.eventType);
        } else {
          input->accepted_pen_contact = platf::pen_event_retains_contact(pen.eventType);
        }
      }
    }
    if (!delivered) {
      sync_failed_pen_delivery(
        pen.eventType,
        pen.penButtons,
        effective_accepted_pen_buttons,
        attempted_contact_release
      );
    }
  }

  /**
   * @brief Called to pass a controller touch message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller touch packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_TOUCH_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      clear_projected_controller_touch_contacts_locked(*input, packet->controllerNumber);
      return;
    }
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (!input->controller_touch_supported_snapshot[packet->controllerNumber]) {
        clear_projected_controller_touch_contacts_locked(*input, packet->controllerNumber);
        return;
      }
      const auto pointer_id = util::endian::little(packet->pointerId);
      const std::int64_t max_pointer = input->controller_touch_max_pointer_snapshot[packet->controllerNumber];
      const bool pointer_supported =
        packet->eventType == LI_TOUCH_EVENT_CANCEL_ALL ||
        max_pointer < 0 ||
        static_cast<std::uint64_t>(pointer_id) <= static_cast<std::uint64_t>(max_pointer);
      if (!pointer_supported) {
        const auto contact_key =
          (static_cast<std::uint64_t>(packet->controllerNumber) << 32) |
          pointer_id;
        input->projected_controller_touch_contacts.erase(contact_key);
        return;
      }
      const std::uint32_t event_mask = input->controller_touch_event_mask_snapshot[packet->controllerNumber];
      if (packet->eventType >= 32 || (event_mask & (1u << packet->eventType)) == 0) {
        return;
      }
    }

    platf::gamepad_touch_t touch {
      {gamepad.id, packet->controllerNumber},
      packet->eventType,
      util::endian::little(packet->pointerId),
      from_clamped_netfloat(packet->x, 0.0f, 1.0f),
      from_clamped_netfloat(packet->y, 0.0f, 1.0f),
      from_clamped_netfloat(packet->pressure, 0.0f, 1.0f),
    };

    platf::gamepad_touch(platf_input, touch);
  }

  /**
   * @brief Called to pass a controller motion message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller motion packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_MOTION_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_motion_t motion {
      {gamepad.id, packet->controllerNumber},
      packet->motionType,
      from_netfloat(packet->x),
      from_netfloat(packet->y),
      from_netfloat(packet->z),
    };

    platf::gamepad_motion(platf_input, motion);
  }

  /**
   * @brief Called to pass a controller battery message to the platform backend.
   * @param input The input context pointer.
   * @param packet The controller battery packet.
   */
  void passthrough(std::shared_ptr<input_t> &input, PSS_CONTROLLER_BATTERY_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';
      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    platf::gamepad_battery_t battery {
      {gamepad.id, packet->controllerNumber},
      packet->batteryState,
      packet->batteryPercentage
    };

    platf::gamepad_battery(platf_input, battery);
  }

  void passthrough(std::shared_ptr<input_t> &input, PNV_MULTI_CONTROLLER_PACKET packet) {
    if (!config::input.controller) {
      return;
    }

    if (packet->controllerNumber < 0 || packet->controllerNumber >= input->gamepads.size()) {
      BOOST_LOG(warning) << "ControllerNumber out of range ["sv << packet->controllerNumber << ']';

      return;
    }

    auto &gamepad = input->gamepads[packet->controllerNumber];

    // If this is an event for a new gamepad, create the gamepad now. Ideally, the client would
    // send a controller arrival instead of this but it's still supported for legacy clients.
    if ((packet->activeGamepadMask & (1 << packet->controllerNumber)) && gamepad.id < 0) {
      auto id = alloc_id(gamepadMask);
      if (id < 0) {
        return;
      }

      // Mark the ordinary allocation in flight so lifecycle collection sees it and
      // active reports do not queue duplicate attach work.
      bool allow_alloc = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        allow_alloc = !input->teardown;
        if (allow_alloc) {
          input->controller_attach_in_flight[packet->controllerNumber] = true;
        }
      }
      if (!allow_alloc) {
        free_id(gamepadMask, id);
        return;
      }

      if (alloc_gamepad_failed(*input, {id, (uint8_t) packet->controllerNumber}, {}, input->feedback_queue)) {
        {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          input->controller_attach_in_flight[packet->controllerNumber] = false;
        }
        free_id(gamepadMask, id);
        return;
      }

      const bool touch_supported = controller_touch_supported_for_input(*input, id);
      const std::int64_t touch_max_pointer = controller_touch_max_pointer_for_input(*input, id);
      const std::uint32_t touch_event_mask = controller_touch_event_mask_for_input(*input, id);
      const bool touch_pressure = controller_touch_uses_pressure_for_input(*input, id);
      bool abort_alloc = false;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->controller_attach_in_flight[packet->controllerNumber] = false;
        abort_alloc = input->teardown || input->pending_controller[packet->controllerNumber].detach;
        if (!abort_alloc) {
          gamepad.id = id;
          set_controller_attached_locked(*input, packet->controllerNumber, true);
          input->controller_touch_supported_snapshot[packet->controllerNumber] = touch_supported;
          input->controller_touch_max_pointer_snapshot[packet->controllerNumber] = touch_max_pointer;
          input->controller_touch_event_mask_snapshot[packet->controllerNumber] = touch_event_mask;
          input->controller_touch_pressure_snapshot[packet->controllerNumber] = touch_pressure;
          // A lifecycle report recorded while this allocation was in flight is
          // satisfied by the published gamepad.
          input->pending_controller[packet->controllerNumber].attach = false;
          input->pending_controller[packet->controllerNumber].has_arrival = false;
        }
      }
      if (abort_alloc) {
        if (platf_input.get()) {
          free_gamepad(platf_input, id);
        } else {
          free_id(gamepadMask, id);
        }
        return;
      }
    } else if (!(packet->activeGamepadMask & (1 << packet->controllerNumber)) && gamepad.id >= 0) {
      // If this is the final event for a gamepad being removed, free the gamepad and return.
      const int id = gamepad.id;
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        gamepad.id = -1;
        set_controller_attached_locked(*input, packet->controllerNumber, false);
      }
      cancel_back_timeout(gamepad);
      free_gamepad(platf_input, id);
      return;
    }

    // If this gamepad has not been initialized, ignore it.
    // This could happen when platf::alloc_gamepad fails
    if (gamepad.id < 0) {
      BOOST_LOG(warning) << "ControllerNumber ["sv << packet->controllerNumber << "] not allocated"sv;
      return;
    }

    std::uint16_t bf = packet->buttonFlags;
    std::uint32_t bf2 = packet->buttonFlags2;
    platf::gamepad_state_t gamepad_state {
      bf | (bf2 << 16),
      packet->leftTrigger,
      packet->rightTrigger,
      packet->leftStickX,
      packet->leftStickY,
      packet->rightStickX,
      packet->rightStickY
    };

    auto bf_new = gamepad_state.buttonFlags;
    switch (gamepad.back_button_state) {
      case button_state_e::UP:
        if (!(platf::BACK & bf_new)) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags &= ~platf::BACK;
        break;
      case button_state_e::DOWN:
        if (platf::BACK & bf_new) {
          gamepad.back_button_state = button_state_e::NONE;
        }
        gamepad_state.buttonFlags |= platf::BACK;
        break;
      case button_state_e::NONE:
        break;
    }

    bf = gamepad_state.buttonFlags ^ gamepad.gamepad_state.buttonFlags;
    bf_new = gamepad_state.buttonFlags;

    if (platf::BACK & bf) {
      if (platf::BACK & bf_new) {
        // Don't emulate home button if timeout < 0
        if (config::input.back_button_timeout >= 0ms) {
          const auto expected_id = gamepad.id;
          const auto generation = ++gamepad.back_timeout_generation;
          auto f = [input, controller = packet->controllerNumber, expected_id, generation]() {
            auto &gamepad = input->gamepads[controller];
            if (gamepad.id != expected_id || gamepad.back_timeout_generation != generation) {
              return;
            }

            gamepad.back_timeout_id = 0;
            auto &state = gamepad.gamepad_state;
            {
              std::lock_guard<std::mutex> lg(input->input_queue_lock);
              bool abort_timer = input->reconcile_pending;
              if (!abort_timer && controller >= 0) {
                abort_timer = has_queued_back_release_locked(*input, controller);
              }
              if (abort_timer || !platf_input.get()) {
                return;
              }

              // Force the back button up
              gamepad.back_button_state = button_state_e::UP;
              state.buttonFlags &= ~platf::BACK;
              platf::gamepad_update(platf_input, gamepad.id, state);

              // Press Home button
              state.buttonFlags |= platf::HOME;
              platf::gamepad_update(platf_input, gamepad.id, state);
            }

            // Sleep for a short time to allow the input to be detected
            std::this_thread::sleep_for(std::chrono::milliseconds(100));

            if (gamepad.id != expected_id || gamepad.back_timeout_generation != generation) {
              return;
            }

            // Release Home promptly even if reconciliation is pending; clearing the
            // local bit without sending Home-up would leave the host holding Home
            // while preserved queued input drains.
            state.buttonFlags &= ~platf::HOME;
            if (!platf_input.get()) {
              return;
            }
            platf::gamepad_update(platf_input, gamepad.id, state);
          };

          gamepad.back_timeout_id = task_pool.pushDelayed(std::move(f), config::input.back_button_timeout).task_id;
        }
      } else if (gamepad.back_timeout_id) {
        cancel_back_timeout(gamepad);
      }
    }

    platf::gamepad_update(platf_input, gamepad.id, gamepad_state);

    gamepad.gamepad_state = gamepad_state;
  }

  enum class batch_result_e {
    batched,  ///< This entry was batched with the source entry
    not_batchable,  ///< Not eligible to batch but continue attempts to batch
    terminate_batch,  ///< Stop trying to batch with this entry
  };

  /**
   * @brief Do not batch relative mouse messages.
   * @param dest Unused.
   * @param src Unused.
   * @return Always terminate_batch; relative deltas are distinct display-bounded events.
   */
  batch_result_e batch(PNV_REL_MOUSE_MOVE_PACKET dest, PNV_REL_MOUSE_MOVE_PACKET src) {
    (void) dest;
    (void) src;
    return batch_result_e::terminate_batch;
  }

  /**
   * @brief Batch two absolute mouse messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_ABS_MOUSE_MOVE_PACKET dest, PNV_ABS_MOUSE_MOVE_PACKET src) {
    // Batching must only happen if the reference width and height don't change
    if (dest->width != src->width || dest->height != src->height) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest absolute position
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Do not batch vertical scroll messages.
   * @param dest Unused.
   * @param src Unused.
   * @return Always terminate_batch; scroll direction/bounds are per-event state.
   */
  batch_result_e batch(PNV_SCROLL_PACKET dest, PNV_SCROLL_PACKET src) {
    (void) dest;
    (void) src;
    return batch_result_e::terminate_batch;
  }

  /**
   * @brief Do not batch horizontal scroll messages.
   * @param dest Unused.
   * @param src Unused.
   * @return Always terminate_batch; scroll direction/bounds are per-event state.
   */
  batch_result_e batch(PSS_HSCROLL_PACKET dest, PSS_HSCROLL_PACKET src) {
    (void) dest;
    (void) src;
    return batch_result_e::terminate_batch;
  }

  /**
   * @brief Batch two controller state messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_MULTI_CONTROLLER_PACKET dest, PNV_MULTI_CONTROLLER_PACKET src) {
    // Do not allow batching if the active controllers change
    if (dest->activeGamepadMask != src->activeGamepadMask) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Do not allow batching if the button state changes on this controller
    if (dest->buttonFlags != src->buttonFlags || dest->buttonFlags2 != src->buttonFlags2) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_TOUCH_PACKET dest, PSS_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two pen messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_PEN_PACKET dest, PSS_PEN_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same type
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Do not allow batching if the button state changes
    if (dest->penButtons != src->penButtons) {
      return batch_result_e::terminate_batch;
    }

    // Do not batch beyond tool changes
    if (dest->toolType != src->toolType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller touch messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_TOUCH_PACKET dest, PSS_CONTROLLER_TOUCH_PACKET src) {
    // Only batch hover or move events
    if (dest->eventType != LI_TOUCH_EVENT_MOVE &&
        dest->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Don't batch beyond state changing events
    if (src->eventType != LI_TOUCH_EVENT_MOVE &&
        src->eventType != LI_TOUCH_EVENT_HOVER) {
      return batch_result_e::terminate_batch;
    }

    // Batched events must be the same pointer ID
    if (dest->pointerId != src->pointerId) {
      return batch_result_e::not_batchable;
    }

    // The pointer must be in the same state
    if (dest->eventType != src->eventType) {
      return batch_result_e::terminate_batch;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two controller motion messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PSS_CONTROLLER_MOTION_PACKET dest, PSS_CONTROLLER_MOTION_PACKET src) {
    // We can only batch entries for the same controller, but allow batching attempts to continue
    // in case we have more packets for this controller later in the queue.
    if (dest->controllerNumber != src->controllerNumber) {
      return batch_result_e::not_batchable;
    }

    // Batched events must be the same sensor
    if (dest->motionType != src->motionType) {
      return batch_result_e::not_batchable;
    }

    // Take the latest state
    *dest = *src;
    return batch_result_e::batched;
  }

  /**
   * @brief Batch two input messages.
   * @param dest The original packet to batch into.
   * @param src A later packet to attempt to batch.
   * @return The status of the batching operation.
   */
  batch_result_e batch(PNV_INPUT_HEADER dest, PNV_INPUT_HEADER src) {
    // We can only batch if the packet types are the same
    if (dest->magic != src->magic) {
      return batch_result_e::terminate_batch;
    }

    // We can only batch certain message types
    switch (util::endian::little(dest->magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        return batch((PNV_REL_MOUSE_MOVE_PACKET) dest, (PNV_REL_MOUSE_MOVE_PACKET) src);
      case MOUSE_MOVE_ABS_MAGIC:
        return batch((PNV_ABS_MOUSE_MOVE_PACKET) dest, (PNV_ABS_MOUSE_MOVE_PACKET) src);
      case SCROLL_MAGIC_GEN5:
        return batch((PNV_SCROLL_PACKET) dest, (PNV_SCROLL_PACKET) src);
      case SS_HSCROLL_MAGIC:
        return batch((PSS_HSCROLL_PACKET) dest, (PSS_HSCROLL_PACKET) src);
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return batch((PNV_MULTI_CONTROLLER_PACKET) dest, (PNV_MULTI_CONTROLLER_PACKET) src);
      case SS_TOUCH_MAGIC:
        return batch((PSS_TOUCH_PACKET) dest, (PSS_TOUCH_PACKET) src);
      case SS_PEN_MAGIC:
        return batch((PSS_PEN_PACKET) dest, (PSS_PEN_PACKET) src);
      case SS_CONTROLLER_TOUCH_MAGIC:
        return batch((PSS_CONTROLLER_TOUCH_PACKET) dest, (PSS_CONTROLLER_TOUCH_PACKET) src);
      case SS_CONTROLLER_MOTION_MAGIC:
        return batch((PSS_CONTROLLER_MOTION_PACKET) dest, (PSS_CONTROLLER_MOTION_PACKET) src);
      default:
        // Not a batchable message type
        return batch_result_e::terminate_batch;
    }
  }

  bool is_replaceable_motion(std::uint32_t magic) {
    switch (magic) {
      case MOUSE_MOVE_ABS_MAGIC:
      case SS_CONTROLLER_MOTION_MAGIC:
        return true;
      default:
        return false;
    }
  }

  bool is_pointer_motion(std::uint32_t magic) {
    return magic == MOUSE_MOVE_REL_MAGIC_GEN5 || magic == MOUSE_MOVE_ABS_MAGIC;
  }

  /**
   * @brief Coalesce adjacent compatible replaceable motion packets to free queue capacity.
   * @param queue The pending input packets.
   * @param max_pairs Maximum adjacent pairs inspected in this call.
   * @return Number of queue entries removed.
   */
  std::size_t compact_adjacent_motion(std::list<queued_input_t> &queue, std::size_t max_pairs) {
    if (queue.size() < 2) {
      return 0;
    }

    std::size_t compacted = 0;
    std::size_t inspected = 0;
    auto prev = queue.begin();
    auto next = prev;
    ++next;
    while (next != queue.end() && inspected < max_pairs) {
      ++inspected;
      auto *prev_payload = reinterpret_cast<PNV_INPUT_HEADER>(prev->data.data());
      if (!is_replaceable_motion(util::endian::little(prev_payload->magic))) {
        ++prev;
        ++next;
        continue;
      }

      auto *next_payload = reinterpret_cast<PNV_INPUT_HEADER>(next->data.data());
      if (is_replaceable_motion(util::endian::little(next_payload->magic)) &&
          batch(prev_payload, next_payload) == batch_result_e::batched) {
        prev->pointer_motion_sequence = std::max(prev->pointer_motion_sequence, next->pointer_motion_sequence);
        prev->pointer_motion_dropped_before =
          std::max(prev->pointer_motion_dropped_before, next->pointer_motion_dropped_before);
        next = queue.erase(next);
        ++compacted;
      } else {
        ++prev;
        ++next;
      }
    }
    return compacted;
  }

  bool can_replace_controller_state(const std::vector<std::uint8_t> &queued, const std::vector<std::uint8_t> &incoming) {
    if (queued.size() < sizeof(NV_MULTI_CONTROLLER_PACKET) ||
        incoming.size() < sizeof(NV_MULTI_CONTROLLER_PACKET)) {
      return false;
    }

    const auto *queued_header = reinterpret_cast<const NV_INPUT_HEADER *>(queued.data());
    const auto *incoming_header = reinterpret_cast<const NV_INPUT_HEADER *>(incoming.data());
    if (util::endian::little(queued_header->magic) != MULTI_CONTROLLER_MAGIC_GEN5 ||
        util::endian::little(incoming_header->magic) != MULTI_CONTROLLER_MAGIC_GEN5) {
      return false;
    }

    const auto *queued_payload = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(queued.data());
    const auto *incoming_payload = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(incoming.data());
    // Differing identity or button state must be preserved as separate transitions.
    return queued_payload->controllerNumber == incoming_payload->controllerNumber &&
           queued_payload->activeGamepadMask == incoming_payload->activeGamepadMask &&
           queued_payload->buttonFlags == incoming_payload->buttonFlags &&
           queued_payload->buttonFlags2 == incoming_payload->buttonFlags2;
  }

  /**
   * @brief Replace the newest queued controller state for the same controller.
   * @param queue The pending input packets.
   * @param incoming The newest full controller state packet.
   * @return True if a queued report was replaced.
   */
  bool replace_controller_state(std::list<queued_input_t> &queue, std::vector<uint8_t> &incoming) {
    if (queue.empty() || !can_replace_controller_state(queue.back().data, incoming)) {
      return false;
    }

    auto &newest = queue.back();
    const auto existing_transition = newest.controller_transition;
    newest.data = std::move(incoming);
    newest.pointer_motion_sequence = 0;
    newest.pointer_motion_dropped_before = 0;
    classify_queued_input(newest);
    newest.controller_transition = replace_controller_transition(
      existing_transition,
      newest.controller_transition.controller_number,
      newest.controller_transition.attached
    );
    return true;
  }

  void passthrough_next_message(std::shared_ptr<input_t> input);

  modifier_pending_regression_result_t run_modifier_pending_regression() {
    modifier_pending_regression_result_t result {};
    const auto backend_key = platf::keyboard_key_identity(VKEY_SHIFT, 0);
    if (!backend_key) {
      return result;
    }
    const auto backend_kpid = make_kpid(*backend_key, platf::keyboard_ownership_flags(VKEY_SHIFT, 0));
    std::lock_guard<std::mutex> lg(key_press_mutex);
    auto existing = key_press.find(backend_kpid);
    const bool had_existing = existing != key_press.end();
    key_press_state_t previous_state {};
    if (had_existing) {
      previous_state = existing->second;
    }

    auto &state = key_press[backend_kpid];
    state = key_press_state_t {};
    const auto current_desktop = platf::input_desktop_identity();
    const auto obsolete_epoch = bump_key_epoch(state, current_desktop);
    pending_key_release_t obsolete_pending {};
    obsolete_pending.backend_kpid = backend_kpid;
    obsolete_pending.epoch = obsolete_epoch;
    obsolete_pending.desktop_identity = current_desktop;
    add_key_pending_ownership(state, obsolete_pending);
    bump_key_epoch(state, current_desktop);
    result.obsolete_pending_not_suppressing = !modifier_held_locked(VKEY_SHIFT, 0);

    pending_key_release_t current_pending {};
    current_pending.backend_kpid = backend_kpid;
    current_pending.epoch = key_epoch_for(state, current_desktop);
    current_pending.desktop_identity = current_desktop;
    add_key_pending_ownership(state, current_pending);
    result.current_pending_suppressing = modifier_held_locked(VKEY_SHIFT, 0);

    if (had_existing) {
      key_press[backend_kpid] = previous_state;
    } else {
      key_press.erase(backend_kpid);
    }
    return result;
  }

  controller_overflow_regression_result_t run_controller_overflow_regression() {
    const bool old_controller = config::input.controller;
    const bool old_mouse = config::input.mouse;
    const bool old_keyboard = config::input.keyboard;
    const bool old_test_fail_alloc = test_fail_controller_allocation;
    const bool old_test_touch_override = test_controller_touch_override_enabled;
    const bool old_test_touch_supported = test_controller_touch_supported;
    const bool old_test_suppress = test_suppress_input_scheduling;
    config::input.controller = true;
    config::input.mouse = true;
    config::input.keyboard = true;
    test_fail_controller_allocation = true;
    test_controller_touch_override_enabled = true;
    test_controller_touch_supported = true;
    test_suppress_input_scheduling = true;

    auto input = std::make_shared<input_t>();
    input->platform_capabilities = platf::platform_caps::pen_touch | platf::platform_caps::controller_touch;
    controller_overflow_regression_result_t result {};

    auto header_bytes = [](std::uint32_t magic, std::size_t size) {
      std::vector<std::uint8_t> data(size, 0);
      auto *header = reinterpret_cast<NV_INPUT_HEADER *>(data.data());
      header->size = util::endian::big(static_cast<std::uint32_t>(size - sizeof(std::uint32_t)));
      header->magic = util::endian::little(magic);
      return data;
    };
    auto state_packet = [&](std::uint8_t trigger) {
      auto data = header_bytes(MULTI_CONTROLLER_MAGIC_GEN5, sizeof(NV_MULTI_CONTROLLER_PACKET));
      auto *packet = reinterpret_cast<NV_MULTI_CONTROLLER_PACKET *>(data.data());
      packet->controllerNumber = 0;
      packet->activeGamepadMask = 1;
      packet->buttonFlags = 0;
      packet->buttonFlags2 = 0;
      packet->leftTrigger = trigger;
      return data;
    };
    auto admit = [&](std::vector<std::uint8_t> &&data) {
      passthrough(input, std::move(data), crypto::PERM::_all_inputs);
    };
    auto drain = [&]() {
      while (!input->input_queue.empty()) {
        passthrough_next_message(input);
      }
    };

    // Admission and drain of an arrival packet, with platform allocation stubbed out.
    auto arrival_data = header_bytes(SS_CONTROLLER_ARRIVAL_MAGIC, sizeof(SS_CONTROLLER_ARRIVAL_PACKET));
    reinterpret_cast<SS_CONTROLLER_ARRIVAL_PACKET *>(arrival_data.data())->controllerNumber = 0;
    admit(std::move(arrival_data));
    drain();
    result.arrival_failure_projected = !input->controller_projection.attached[0];

    // Full-queue admission replaces the newest compatible controller report while
    // preserving its controller transition sequence.
    auto filler_data = header_bytes(MOUSE_MOVE_REL_MAGIC_GEN5, sizeof(NV_REL_MOUSE_MOVE_PACKET));
    input->input_queue.clear();
    input->drain_scheduled = false;
    while (input->input_queue.size() < MAX_INPUT_QUEUE_DEPTH - 1) {
      admit(std::vector<std::uint8_t>(filler_data));
    }
    admit(state_packet(1));
    const auto replaced_sequence = input->input_queue.back().controller_transition.sequence;
    admit(state_packet(2));
    result.replacement_preserved_sequence =
      replaced_sequence > 0 &&
      input->input_queue.back().controller_transition.sequence == replaced_sequence;

    // Drain two compatible controller reports: batching keeps the newer sequence,
    // and allocation failure refreshes projected attachment.
    input->input_queue.clear();
    input->drain_scheduled = false;
    admit(state_packet(3));
    admit(state_packet(4));
    drain();
    result.batching_preserved_sequence =
      !input->controller_projection.attached[0] &&
      input->controller_projection.latest_sequence[0] == 0;
    result.allocation_failure_projected = !input->controller_projection.attached[0];

    // Fill the queue with noncompactable relative-mouse packets, then drop a
    // controller-touch cancel packet at the full-queue admission boundary.
    input->input_queue.clear();
    input->drain_scheduled = false;
    while (input->input_queue.size() < MAX_INPUT_QUEUE_DEPTH) {
      admit(std::vector<std::uint8_t>(filler_data));
    }
    result.queue_was_full = input->input_queue.size() == MAX_INPUT_QUEUE_DEPTH;

    const key_press_id_t client_kpid = make_kpid(0x57, 0);
    const key_press_id_t host_kpid = make_kpid(0x57, 0);
    const key_press_id_t backend_kpid = make_kpid(0x57, 0);
    input->held_keys[client_kpid] = key_hold_t {host_kpid, backend_kpid};
    input->held_key_synthetic_modifiers[client_kpid] = 0;
    input->projected_held_keys.insert(client_kpid);
    key_press[backend_kpid] = key_press_state_t {1, 0, 1, 0};
    const auto repeat_generation = ++key_press_repeat_generation;
    key_press_repeat_owner = input.get();
    key_press_repeat_client_kpid = client_kpid;

    auto touch_cancel = header_bytes(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
    auto *touch_packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(touch_cancel.data());
    touch_packet->controllerNumber = 0;
    touch_packet->eventType = LI_TOUCH_EVENT_CANCEL_ALL;
    admit(std::move(touch_cancel));

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->controller_attached[0] = true;
      input->controller_projection.attached[0] = true;
      input->controller_touch_supported_snapshot[0] = true;
      input->controller_touch_max_pointer_snapshot[0] = 1;
      input->controller_touch_event_mask_snapshot[0] = 0xFFFFFFFFu;
    }
    auto unsupported_touch = header_bytes(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
    auto *unsupported_packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(unsupported_touch.data());
    unsupported_packet->controllerNumber = 0;
    unsupported_packet->eventType = LI_TOUCH_EVENT_DOWN;
    unsupported_packet->pointerId = util::endian::little(static_cast<std::uint32_t>(2));
    admit(std::move(unsupported_touch));
    result.unsupported_controller_touch_pointer_dropped =
      input->input_queue.size() == MAX_INPUT_QUEUE_DEPTH &&
      !input->reconcile_pending &&
      !input->reconcile_after_drain;

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->controller_touch_event_mask_snapshot[0] = 1u << LI_TOUCH_EVENT_DOWN;
    }
    auto unsupported_event = header_bytes(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
    auto *unsupported_event_packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(unsupported_event.data());
    unsupported_event_packet->controllerNumber = 0;
    unsupported_event_packet->eventType = LI_TOUCH_EVENT_HOVER;
    unsupported_event_packet->pointerId = util::endian::little(static_cast<std::uint32_t>(0));
    admit(std::move(unsupported_event));
    result.unsupported_controller_touch_event_dropped =
      input->input_queue.size() == MAX_INPUT_QUEUE_DEPTH &&
      !input->reconcile_pending &&
      !input->reconcile_after_drain;

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->drain_scheduled = false;
      input->projected_controller_touch_contacts.clear();
      input->controller_attached[0] = true;
      input->controller_projection.attached[0] = true;
      input->controller_touch_supported_snapshot[0] = true;
      input->controller_touch_max_pointer_snapshot[0] = 1;
      input->controller_touch_event_mask_snapshot[0] = 0xFFFFFFFFu;
    }
    auto replacement_down = header_bytes(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
    auto *replacement_packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(replacement_down.data());
    replacement_packet->controllerNumber = 0;
    replacement_packet->eventType = LI_TOUCH_EVENT_DOWN;
    replacement_packet->pointerId = util::endian::little(static_cast<std::uint32_t>(0));
    admit(std::move(replacement_down));
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      set_controller_attached_locked(*input, 0, false);
      result.detach_rebuild_preserved_queued_controller_touch =
        input->projected_controller_touch_contacts.find(0) != input->projected_controller_touch_contacts.end() &&
        !input->input_queue.empty();
    }

    {
      auto set_netfloat = [](netfloat field, float value) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &value, sizeof(bits));
        for (int i = 0; i < 4; ++i) {
          field[i] = static_cast<std::uint8_t>((bits >> (i * 8)) & 0xFF);
        }
      };
      auto controller_touch_packet = [&](std::uint8_t event_type, std::uint32_t pointer_id, float pressure) {
        auto data = header_bytes(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
        auto *packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(data.data());
        packet->controllerNumber = 0;
        packet->eventType = event_type;
        packet->pointerId = util::endian::little(pointer_id);
        set_netfloat(packet->pressure, pressure);
        return data;
      };
      auto unmapped_up = controller_touch_packet(LI_TOUCH_EVENT_UP, 7, 0.0f);
      auto pressure_up_active = controller_touch_packet(LI_TOUCH_EVENT_UP, 7, 1.0f);
      auto pressure_up_idle = controller_touch_packet(LI_TOUCH_EVENT_UP, 7, 0.0f);
      auto pressure_move_active = controller_touch_packet(LI_TOUCH_EVENT_MOVE, 7, 1.0f);
      auto pressure_move_idle = controller_touch_packet(LI_TOUCH_EVENT_MOVE, 7, 0.0f);

      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->controller_attached[0] = true;
      input->controller_projection.attached[0] = true;
      input->controller_touch_supported_snapshot[0] = true;
      input->controller_touch_max_pointer_snapshot[0] = 0xFFFFFFFFLL;
      input->controller_touch_event_mask_snapshot[0] = 0xFFFFFFFFu;
      input->controller_touch_pressure_snapshot[0] = false;
      input->projected_controller_touch_contacts.clear();
      result.unmapped_controller_touch_release_noop = !dropped_packet_changes_hold_locked(*input, unmapped_up);
      input->projected_controller_touch_contacts.insert(static_cast<std::uint64_t>(7));
      result.projected_controller_touch_release_reconciles = dropped_packet_changes_hold_locked(*input, unmapped_up);
      input->projected_controller_touch_contacts.clear();

      input->controller_touch_pressure_snapshot[0] = true;
      const auto *pressure_active_packet =
        reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(pressure_up_active.data());
      const auto *pressure_idle_packet =
        reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(pressure_move_idle.data());
      apply_projected_controller_touch_transition_locked(*input, 0, pressure_active_packet);
      const bool projected_pressure_contact = input->projected_controller_touch_contacts.find(7) != input->projected_controller_touch_contacts.end();
      apply_projected_controller_touch_transition_locked(*input, 0, pressure_idle_packet);
      const bool cleared_pressure_contact = input->projected_controller_touch_contacts.find(7) == input->projected_controller_touch_contacts.end();
      input->projected_controller_touch_contacts.clear();
      const bool idle_up_noop = !dropped_packet_changes_hold_locked(*input, pressure_up_idle);
      const bool active_up_effect = dropped_packet_changes_hold_locked(*input, pressure_up_active);
      input->projected_controller_touch_contacts.insert(static_cast<std::uint64_t>(7));
      const bool idle_move_effect = dropped_packet_changes_hold_locked(*input, pressure_move_idle);
      const bool active_move_noop = !dropped_packet_changes_hold_locked(*input, pressure_move_active);
      input->projected_controller_touch_contacts.clear();
      input->controller_touch_pressure_snapshot[0] = false;
      result.pressure_driven_controller_touch_classified =
        projected_pressure_contact && cleared_pressure_contact &&
        idle_up_noop && active_up_effect && idle_move_effect && active_move_noop;
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->drain_scheduled = false;
      input->shortcutFlags = 0;
      input->projected_held_keys.clear();
      input->projected_conditional_shortcut_keys.clear();
      auto modifier_down = [&](std::uint8_t key_code) {
        auto data = header_bytes(KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
        auto *keyboard = reinterpret_cast<NV_KEYBOARD_PACKET *>(data.data());
        keyboard->keyCode = key_code;
        queued_input_t entry {};
        entry.data = std::move(data);
        classify_queued_input(entry);
        input->input_queue.push_back(std::move(entry));
      };
      modifier_down(0x10);  // Shift
      modifier_down(0x11);  // Control
      modifier_down(0x12);  // Alt
      auto shortcut_down = header_bytes(KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
      reinterpret_cast<NV_KEYBOARD_PACKET *>(shortcut_down.data())->keyCode = 0x4E;  // N
      result.shortcut_key_drop_noop = !dropped_packet_changes_hold_locked(*input, shortcut_down);

      auto binding_it = config::input.keybindings.find(0x4E);
      const bool had_binding = binding_it != config::input.keybindings.end();
      const int old_binding = had_binding ? binding_it->second : 0;
      config::input.keybindings[0x4E] = 0x10;
      auto queue_key = [&](std::uint32_t magic, std::uint8_t key_code) {
        auto data = header_bytes(magic, sizeof(NV_KEYBOARD_PACKET));
        reinterpret_cast<NV_KEYBOARD_PACKET *>(data.data())->keyCode = key_code;
        queued_input_t entry {};
        entry.data = std::move(data);
        classify_queued_input(entry);
        input->input_queue.push_back(std::move(entry));
      };
      queue_key(KEY_DOWN_EVENT_MAGIC, 0x4E);  // N mapped to Shift, consumed as shortcut
      queue_key(KEY_UP_EVENT_MAGIC, 0x10);    // release real Shift
      auto f1_down = header_bytes(KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
      reinterpret_cast<NV_KEYBOARD_PACKET *>(f1_down.data())->keyCode = 0x70;  // F1
      queued_input_t f1_entry {};
      f1_entry.data = std::move(f1_down);
      classify_queued_input(f1_entry);
      record_projected_hold_transition(*input, f1_entry);
      result.shortcut_consumed_not_modifier_hold =
        input->projected_held_keys.find(f1_entry.hold_key_kpid) != input->projected_held_keys.end();
      input->input_queue.clear();
      input->projected_held_keys.clear();
      input->projected_conditional_shortcut_keys.clear();
      if (had_binding) {
        config::input.keybindings[0x4E] = old_binding;
      } else {
        config::input.keybindings.erase(0x4E);
      }
    }

    // Conditional shortcut obligation: predicted consumption is not a host hold,
    // but a dropped release must reconcile until dispatch confirms that the
    // preceding modifier injections actually took effect.
    {
      auto make_key_entry = [&](std::uint32_t magic, std::uint8_t key_code) {
        auto data = header_bytes(magic, sizeof(NV_KEYBOARD_PACKET));
        reinterpret_cast<NV_KEYBOARD_PACKET *>(data.data())->keyCode = key_code;
        queued_input_t entry {};
        entry.data = std::move(data);
        classify_queued_input(entry);
        if (entry.hold_transition != hold_transition_e::NONE) {
          entry.hold_transition_seq = ++input->next_hold_transition_seq;
        }
        return entry;
      };
      auto queue_modifier = [&](std::uint8_t key_code) {
        auto data = header_bytes(KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
        reinterpret_cast<NV_KEYBOARD_PACKET *>(data.data())->keyCode = key_code;
        queued_input_t entry {};
        entry.data = std::move(data);
        classify_queued_input(entry);
        input->input_queue.push_back(std::move(entry));
      };

      queued_input_t conditional_down {};
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->input_queue.clear();
        input->projected_held_keys.clear();
        input->projected_key_latest_seq.clear();
        input->projected_conditional_shortcut_keys.clear();
        input->shortcutFlags = 0;
        queue_modifier(0x10);  // Shift
        queue_modifier(0x11);  // Control
        queue_modifier(0x12);  // Alt
        conditional_down = make_key_entry(KEY_DOWN_EVENT_MAGIC, 0x4E);  // N
        record_projected_hold_transition(*input, conditional_down);
        input->input_queue.push_back(conditional_down);
        auto conditional_up = header_bytes(KEY_UP_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
        reinterpret_cast<NV_KEYBOARD_PACKET *>(conditional_up.data())->keyCode = 0x4E;
        result.shortcut_conditional_release_reconciles =
          input->projected_conditional_shortcut_keys.count(conditional_down.hold_key_kpid) == 1 &&
          input->projected_held_keys.count(conditional_down.hold_key_kpid) == 0 &&
          dropped_packet_changes_hold_locked(*input, conditional_up);
      }

      // Dispatch consumed the shortcut, so completion clears the conditional
      // obligation and a later dropped key-up is a no-op.
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->input_queue.clear();
        input->held_keys.erase(conditional_down.hold_key_kpid);
      }
      complete_projected_hold_transition(input, conditional_down);
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        auto later_up = header_bytes(KEY_UP_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET));
        reinterpret_cast<NV_KEYBOARD_PACKET *>(later_up.data())->keyCode = 0x4E;
        result.shortcut_consumed_conditional_cleared =
          input->projected_conditional_shortcut_keys.count(conditional_down.hold_key_kpid) == 0 &&
          input->projected_held_keys.count(conditional_down.hold_key_kpid) == 0 &&
          !dropped_packet_changes_hold_locked(*input, later_up);
      }

      // Dispatch injected an ordinary hold because a modifier injection failed;
      // completion must project the key held and drop the obligation.
      queued_input_t ordinary_down {};
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        input->input_queue.clear();
        input->projected_held_keys.clear();
        input->projected_key_latest_seq.clear();
        input->projected_conditional_shortcut_keys.clear();
        input->shortcutFlags = 0;
        queue_modifier(0x10);
        queue_modifier(0x11);
        queue_modifier(0x12);
        ordinary_down = make_key_entry(KEY_DOWN_EVENT_MAGIC, 0x4E);
        record_projected_hold_transition(*input, ordinary_down);
        input->held_keys[ordinary_down.hold_key_kpid] =
          key_hold_t {ordinary_down.hold_key_kpid, ordinary_down.hold_key_kpid};
      }
      complete_projected_hold_transition(input, ordinary_down);
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        result.shortcut_conditional_ordinary_hold_projected =
          input->projected_held_keys.count(ordinary_down.hold_key_kpid) == 1 &&
          input->projected_conditional_shortcut_keys.count(ordinary_down.hold_key_kpid) == 0;
        input->held_keys.erase(ordinary_down.hold_key_kpid);
        input->projected_held_keys.clear();
        input->projected_key_latest_seq.clear();
        input->projected_conditional_shortcut_keys.clear();
        input->input_queue.clear();
        input->shortcutFlags = 0;
      }
    }

    result.reconciliation_requested = input->reconcile_pending || input->reconcile_after_drain;
    result.held_key_retained =
      input->held_keys.find(client_kpid) != input->held_keys.end() &&
      key_press[backend_kpid].active_count == 1;
    result.key_repeat_retained =
      key_press_repeat_owner == input.get() &&
      key_press_repeat_client_kpid == client_kpid &&
      key_press_repeat_generation == repeat_generation;

    key_press.erase(backend_kpid);
    key_press_repeat_owner = nullptr;
    key_press_repeat_client_kpid = 0;
    config::input.controller = old_controller;
    config::input.mouse = old_mouse;
    config::input.keyboard = old_keyboard;
    test_fail_controller_allocation = old_test_fail_alloc;
    test_controller_touch_override_enabled = old_test_touch_override;
    test_controller_touch_supported = old_test_touch_supported;
    test_suppress_input_scheduling = old_test_suppress;
    return result;
  }

  touch_projection_regression_result_t run_touch_projection_regression() {
    const bool old_mouse = config::input.mouse;
    const bool old_controller = config::input.controller;
    const bool old_suppress = test_suppress_input_scheduling;
    config::input.mouse = true;
    config::input.controller = true;
    test_suppress_input_scheduling = true;

    auto input = std::make_shared<input_t>();
    input->platform_capabilities = platf::platform_caps::pen_touch | platf::platform_caps::controller_touch;
    touch_projection_regression_result_t result {};

    auto make_packet = [](std::uint32_t magic, std::size_t size) {
      std::vector<std::uint8_t> data(size, 0);
      auto *header = reinterpret_cast<NV_INPUT_HEADER *>(data.data());
      header->size = util::endian::big(static_cast<std::uint32_t>(size - sizeof(std::uint32_t)));
      header->magic = util::endian::little(magic);
      return data;
    };
    auto touch_packet = [&](std::uint32_t pointer_id, std::uint8_t event_type) {
      auto data = make_packet(SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET));
      auto *packet = reinterpret_cast<SS_TOUCH_PACKET *>(data.data());
      packet->eventType = event_type;
      packet->pointerId = util::endian::little(pointer_id);
      return data;
    };

    // A rejected new contact is removed when no later queued transition exists.
    passthrough(input, touch_packet(1, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    const bool admitted = input->projected_touch_contacts.find(1) != input->projected_touch_contacts.end();
    input->input_queue.clear();
    input->drain_scheduled = false;
    sync_failed_touch_delivery(input, 1, LI_TOUCH_EVENT_MOVE);
    result.rejected_new_contact_removed =
      admitted && input->projected_touch_contacts.find(1) == input->projected_touch_contacts.end();

    // A failed MOVE preserves an already-accepted contact.
    passthrough(input, touch_packet(2, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    input->input_queue.clear();
    input->drain_scheduled = false;
    input->accepted_touch_contacts.insert(2);
    sync_failed_touch_delivery(input, 2, LI_TOUCH_EVENT_MOVE);
    result.accepted_contact_preserved_on_failed_move =
      input->projected_touch_contacts.find(2) != input->projected_touch_contacts.end();

    // A later queued DOWN for the same pointer is preserved across failure sync.
    passthrough(input, touch_packet(3, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    passthrough(input, touch_packet(3, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    const bool later_down_queued = !input->input_queue.empty();
    sync_failed_touch_delivery(input, 3, LI_TOUCH_EVENT_MOVE);
    result.later_queued_down_preserved =
      later_down_queued &&
      input->projected_touch_contacts.find(3) != input->projected_touch_contacts.end();

    input->input_queue.clear();
    input->projected_touch_contacts.clear();
    input->drain_scheduled = false;
    passthrough(input, touch_packet(250, 0xFF), crypto::PERM::_all_inputs);
    result.unknown_touch_event_dropped =
      input->input_queue.empty() &&
      input->projected_touch_contacts.find(250) == input->projected_touch_contacts.end();

    auto pen_invalid = make_packet(SS_PEN_MAGIC, sizeof(SS_PEN_PACKET));
    reinterpret_cast<SS_PEN_PACKET *>(pen_invalid.data())->eventType = 0xFF;
    passthrough(input, std::move(pen_invalid), crypto::PERM::_all_inputs);
    result.invalid_pen_event_dropped = input->input_queue.empty();

    auto pen_packet = [&](std::uint8_t event_type, std::uint8_t pen_buttons) {
      auto data = make_packet(SS_PEN_MAGIC, sizeof(SS_PEN_PACKET));
      auto *packet = reinterpret_cast<SS_PEN_PACKET *>(data.data());
      packet->eventType = event_type;
      packet->penButtons = pen_buttons;
      return data;
    };
    passthrough(input, pen_packet(LI_TOUCH_EVENT_UP, LI_PEN_BUTTON_PRIMARY), crypto::PERM::_all_inputs);
    input->input_queue.clear();
    input->drain_scheduled = false;
    const auto pen_move_after_up = pen_packet(LI_TOUCH_EVENT_MOVE, 0);
    result.pen_up_buttons_preserved_for_recovery =
      pen_packet_changes_hold_locked(*input, pen_move_after_up);

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->projected_touch_contacts.clear();
      input->accepted_pen_contact = false;
      input->accepted_pen_buttons = 0;
      input->projected_pen_contact = false;
      input->projected_pen_buttons = 0;
    }
    const auto idle_touch_cancel = touch_packet(301, LI_TOUCH_EVENT_CANCEL_ALL);
    const auto idle_pen_cancel = pen_packet(LI_TOUCH_EVENT_CANCEL_ALL, 0);
    result.idle_cancel_noop =
      !touch_packet_changes_hold_locked(*input, idle_touch_cancel) &&
      !pen_packet_changes_hold_locked(*input, idle_pen_cancel);

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->accepted_pen_contact = false;
      input->accepted_pen_buttons = 0;
      input->projected_pen_contact = false;
      input->projected_pen_buttons = 0;
      const bool backend_hover_retained = platf::pen_event_retains_contact(LI_TOUCH_EVENT_HOVER);
      auto pen_hover = pen_packet(LI_TOUCH_EVENT_HOVER, 0);
      record_projected_contact_transition(*input, pen_hover);
      result.pen_hover_projection_matches_backend =
        input->projected_pen_contact == backend_hover_retained;
      input->accepted_pen_contact = backend_hover_retained;
      result.pen_hover_cancel_matches_backend =
        pen_packet_changes_hold_locked(*input, idle_pen_cancel) == backend_hover_retained;

      auto pen_down = pen_packet(LI_TOUCH_EVENT_DOWN, 0);
      record_projected_contact_transition(*input, pen_down);
      input->accepted_pen_contact = platf::pen_event_retains_contact(LI_TOUCH_EVENT_DOWN);
      result.pen_contact_cancel_recovery_preserved =
        input->projected_pen_contact &&
        input->accepted_pen_contact &&
        pen_packet_changes_hold_locked(*input, idle_pen_cancel);

      input->projected_pen_contact = false;
      input->accepted_pen_contact = false;
      auto pen_hover_buttons = pen_packet(LI_TOUCH_EVENT_HOVER, LI_PEN_BUTTON_PRIMARY);
      record_projected_contact_transition(*input, pen_hover_buttons);
      input->accepted_pen_buttons = LI_PEN_BUTTON_PRIMARY;
      result.pen_button_cancel_recovery_preserved =
        pen_packet_changes_hold_locked(*input, idle_pen_cancel);

      input->accepted_pen_contact = false;
      input->accepted_pen_buttons = 0;
      input->projected_pen_contact = false;
      input->projected_pen_buttons = 0;

      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_contacts.insert(10);
      input->accepted_touch_contacts.insert(11);
      auto queued_touch_cancel = touch_packet(0, LI_TOUCH_EVENT_CANCEL_ALL);
      queued_input_t touch_cancel_entry {};
      touch_cancel_entry.data = queued_touch_cancel;
      input->input_queue.push_back(std::move(touch_cancel_entry));
      auto touch_cancel = touch_packet(0, LI_TOUCH_EVENT_CANCEL_ALL);
      result.queued_touch_release_resolves_cancel =
        !touch_packet_changes_hold_locked(*input, touch_cancel);
      input->input_queue.clear();
      input->accepted_touch_contacts.insert(10);
      input->accepted_touch_contacts.insert(11);
      auto queued_touch_up = touch_packet(11, LI_TOUCH_EVENT_UP);
      queued_input_t touch_up_entry {};
      touch_up_entry.data = queued_touch_up;
      input->input_queue.push_back(std::move(touch_up_entry));
      auto touch_up = touch_packet(11, LI_TOUCH_EVENT_UP);
      result.queued_touch_release_resolves_pointer =
        !touch_packet_changes_hold_locked(*input, touch_up);

      input->input_queue.clear();
      input->accepted_pen_contact = true;
      input->accepted_pen_buttons = LI_PEN_BUTTON_PRIMARY;
      input->projected_pen_contact = false;
      input->projected_pen_buttons = 0;
      auto queued_pen_cancel = pen_packet(LI_TOUCH_EVENT_CANCEL_ALL, 0);
      queued_input_t pen_cancel_entry {};
      pen_cancel_entry.data = queued_pen_cancel;
      input->input_queue.push_back(std::move(pen_cancel_entry));
      auto pen_cancel = pen_packet(LI_TOUCH_EVENT_CANCEL_ALL, 0);
      result.queued_pen_release_resolves_cancel =
        !pen_packet_changes_hold_locked(*input, pen_cancel);

      input->input_queue.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->projected_touch_contacts.clear();
      input->accepted_pen_contact = false;
      input->accepted_pen_buttons = 0;
    }

    auto controller_touch_invalid = make_packet(SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET));
    auto *controller_touch_packet = reinterpret_cast<SS_CONTROLLER_TOUCH_PACKET *>(controller_touch_invalid.data());
    controller_touch_packet->controllerNumber = 0;
    controller_touch_packet->eventType = 0xFF;
    passthrough(input, std::move(controller_touch_invalid), crypto::PERM::_all_inputs);
    result.invalid_controller_touch_event_dropped =
      input->input_queue.empty() &&
      input->projected_controller_touch_contacts.empty();

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      for (std::uint32_t pointer_id = 0; pointer_id < MAX_ACCEPTED_TOUCH_CONTACTS + 8; ++pointer_id) {
        record_accepted_touch_event_locked(*input, LI_TOUCH_EVENT_DOWN, pointer_id, false);
      }
      result.accepted_contacts_bounded =
        input->accepted_touch_contacts.size() == MAX_ACCEPTED_TOUCH_CONTACTS;
    }

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      for (std::uint32_t pointer_id = 0; pointer_id < MAX_PROJECTED_TOUCH_CONTACTS; ++pointer_id) {
        input->projected_touch_contacts.insert(pointer_id);
      }
      input->accepted_touch_contacts.insert(200);
    }
    sync_failed_touch_delivery(input, 200, LI_TOUCH_EVENT_MOVE);
    result.failure_correction_projection_capped =
      input->projected_touch_contacts.size() == MAX_PROJECTED_TOUCH_CONTACTS &&
      input->projected_touch_contacts.find(200) == input->projected_touch_contacts.end() &&
      input->accepted_touch_contacts.find(200) != input->accepted_touch_contacts.end();
    auto capped_move = touch_packet(200, LI_TOUCH_EVENT_MOVE);
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      result.capped_accepted_move_noop =
        !touch_packet_changes_hold_locked(*input, capped_move) &&
        input->projected_touch_contacts.size() == MAX_PROJECTED_TOUCH_CONTACTS;
      auto unknown_touch_release = touch_packet(77, LI_TOUCH_EVENT_UP);
      result.full_projection_touch_release_reconciles =
        touch_packet_changes_hold_locked(*input, unknown_touch_release);
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      result.unknown_touch_release_noop =
        !touch_packet_changes_hold_locked(*input, unknown_touch_release);
    }

    input->input_queue.clear();
    input->projected_touch_contacts.clear();
    input->accepted_touch_contacts.clear();
    input->accepted_touch_active_contacts.clear();
    input->drain_scheduled = false;
    passthrough(input, touch_packet(4, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    passthrough(input, touch_packet(4, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    passthrough(input, touch_packet(5, LI_TOUCH_EVENT_DOWN), crypto::PERM::_all_inputs);
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->accepted_touch_contacts.insert(99);
      input->projected_touch_contacts.insert(99);
      record_accepted_touch_event_locked(*input, LI_TOUCH_EVENT_MOVE, 4, true);
      result.backend_cancel_cleared_accepted =
        input->accepted_touch_contacts.find(99) == input->accepted_touch_contacts.end() &&
        input->accepted_touch_contacts.find(4) != input->accepted_touch_contacts.end();
      result.backend_cancel_cleared_stale_projected =
        input->projected_touch_contacts.find(99) == input->projected_touch_contacts.end();
      result.backend_cancel_preserved_queued_transition =
        input->projected_touch_contacts.find(4) != input->projected_touch_contacts.end() &&
        input->projected_touch_contacts.find(5) != input->projected_touch_contacts.end() &&
        !input->input_queue.empty();
    }

    // A failed release for an absent pointer must not cancel an unrelated active
    // contact or discard queued touch input.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->touch_cancel_pending = false;
      input->accepted_touch_contacts.insert(7);
      input->accepted_touch_active_contacts.insert(7);
      input->projected_touch_contacts.insert(7);
      auto queued_touch = touch_packet(7, LI_TOUCH_EVENT_DOWN);
      queued_input_t queued_entry {};
      queued_entry.data = queued_touch;
      input->input_queue.push_back(std::move(queued_entry));
    }
    sync_failed_touch_delivery(input, 8, LI_TOUCH_EVENT_UP);
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      result.failed_absent_pointer_release_not_terminal =
        !input->touch_cancel_pending &&
        !input->input_queue.empty() &&
        input->accepted_touch_contacts.count(7) == 1 &&
        input->accepted_touch_contacts.count(8) == 0;
    }

    // A failed release of a retained accepted pointer is terminal and discards
    // queued contact input so the cancel recovery owns the queue.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->touch_cancel_pending = false;
      input->accepted_touch_contacts.insert(7);
      input->accepted_touch_active_contacts.insert(7);
      input->projected_touch_contacts.insert(7);
      auto queued_touch = touch_packet(7, LI_TOUCH_EVENT_DOWN);
      queued_input_t queued_entry {};
      queued_entry.data = queued_touch;
      input->input_queue.push_back(std::move(queued_entry));
    }
    sync_failed_touch_delivery(input, 7, LI_TOUCH_EVENT_UP);
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      result.failed_accepted_pointer_release_terminal =
        input->touch_cancel_pending && input->input_queue.empty();
    }

    // CANCEL_ALL remains unconditionally terminal even without retained contacts.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->touch_cancel_pending = false;
    }
    sync_failed_touch_delivery(input, 12345, LI_TOUCH_EVENT_CANCEL_ALL);
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      result.failed_cancel_all_terminal = input->touch_cancel_pending;
      input->touch_cancel_pending = false;
      input->input_queue.clear();
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
    }

    config::input.mouse = old_mouse;
    config::input.controller = old_controller;
    test_suppress_input_scheduling = old_suppress;
    return result;
  }

  /**
   * @brief Called on a thread pool thread to process an input message.
   * @param input The input context pointer.
   */
  void passthrough_next_message(std::shared_ptr<input_t> input) {
    // 'entry' backs the 'payload' pointer, so they must remain in scope together
    queued_input_t entry;
    PNV_INPUT_HEADER payload = nullptr;
    bool has_entry = false;
    bool more = false;
    bool reject_button_down = false;
    bool skip_contact = false;
    bool start_deferred_reconcile = false;
    bool deferred_reconcile_after_dispatch = false;
    bool right_button_down_in_flight = false;
    bool touch_packet_in_flight = false;
    bool pen_packet_in_flight = false;

    // Lock the input queue while batching, but release it before sending
    // the input to the OS. This avoids potentially lengthy lock contention
    // in the control stream thread while input is being processed by the OS.
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);

      if (input->input_queue.empty()) {
        // If all entries have already been processed, release drain ownership
        input->drain_scheduled = false;
        if (input->reconcile_after_drain) {
          apply_deferred_controller_lifecycle_locked(*input);
          input->reconcile_after_drain = false;
          start_deferred_reconcile = true;
        }
      } else {
        // Pop off the first entry, which we will send
        entry = std::move(input->input_queue.front());
        payload = (PNV_INPUT_HEADER) entry.data.data();
        input->input_queue.pop_front();
        has_entry = true;
        if (entry.right_button_down) {
          input->right_button_down_in_flight = true;
          right_button_down_in_flight = true;
        }

        // Try to batch with remaining items on the queue, bounding how many entries
        // are inspected so a large queue cannot make batching quadratic.
        std::size_t inspected = 0;
        auto i = input->input_queue.begin();
        while (i != input->input_queue.end() && inspected < INPUT_BATCH_SCAN_LIMIT) {
          auto &batchable_entry = *i;
          auto batchable_payload = (PNV_INPUT_HEADER) batchable_entry.data.data();
          ++inspected;

          auto batch_result = batch(payload, batchable_payload);
          if (batch_result == batch_result_e::terminate_batch) {
            // Stop batching
            break;
          } else if (batch_result == batch_result_e::batched) {
            // Keep the newest motion sequence and drop prefix when coalescing.
            entry.pointer_motion_sequence = std::max(entry.pointer_motion_sequence, batchable_entry.pointer_motion_sequence);
            entry.pointer_motion_dropped_before =
              std::max(entry.pointer_motion_dropped_before, batchable_entry.pointer_motion_dropped_before);
            batch_controller_transition(entry.controller_transition, batchable_entry.controller_transition);
            // Erase this entry since it was batched
            i = input->input_queue.erase(i);
          } else {
            // We couldn't batch this entry, but try to batch later entries.
            i++;
          }
        }

        const auto payload_magic = util::endian::little(payload->magic);
        if (payload_magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 &&
            input->last_processed_pointer_motion_sequence > 0 &&
            input->last_processed_pointer_motion_sequence <= entry.pointer_motion_marker &&
            (!input->last_processed_pointer_motion_delivered ||
             input->last_processed_pointer_motion_stale)) {
          ++input->dropped_input_count;
          reject_button_down = true;
        }

        if ((payload_magic == SS_TOUCH_MAGIC && input->touch_cancel_pending) ||
            (payload_magic == SS_PEN_MAGIC && input->pen_cancel_pending)) {
          // The matching contact domain is awaiting cancellation; never dispatch
          // queued contacts ahead of the retried CANCEL_ALL.
          skip_contact = true;
        }

        if (has_entry && !reject_button_down && !skip_contact) {
          if (payload_magic == SS_TOUCH_MAGIC && entry.data.size() >= sizeof(SS_TOUCH_PACKET)) {
            const auto *touch_packet = reinterpret_cast<const SS_TOUCH_PACKET *>(payload);
            input->has_in_flight_touch_packet = true;
            input->in_flight_touch_event_type = touch_packet->eventType;
            input->in_flight_touch_pointer_id = util::endian::little(touch_packet->pointerId);
            touch_packet_in_flight = true;
          } else if (payload_magic == SS_PEN_MAGIC && entry.data.size() >= sizeof(SS_PEN_PACKET)) {
            const auto *pen_packet = reinterpret_cast<const SS_PEN_PACKET *>(payload);
            input->has_in_flight_pen_packet = true;
            input->in_flight_pen_event_type = pen_packet->eventType;
            input->in_flight_pen_buttons = pen_packet->penButtons;
            pen_packet_in_flight = true;
          }
        }

        more = !input->input_queue.empty();
        if (!more) {
          input->drain_scheduled = false;
        }
      }
    }

    if (has_entry && !reject_button_down && !skip_contact) {
      // Print the final input packet
      input::print((void *) payload);

      // Send the batched input to the OS
      switch (util::endian::little(payload->magic)) {
        case MOUSE_MOVE_REL_MAGIC_GEN5:
          passthrough(input, (PNV_REL_MOUSE_MOVE_PACKET) payload, entry.pointer_motion_sequence, entry.pointer_motion_dropped_before);
          break;
        case MOUSE_MOVE_ABS_MAGIC:
          passthrough(input, (PNV_ABS_MOUSE_MOVE_PACKET) payload, entry.pointer_motion_sequence, entry.pointer_motion_dropped_before);
          break;
        case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
        case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
          passthrough(input, (PNV_MOUSE_BUTTON_PACKET) payload);
          break;
        case SCROLL_MAGIC_GEN5:
          passthrough(input, (PNV_SCROLL_PACKET) payload);
          break;
        case SS_HSCROLL_MAGIC:
          passthrough(input, (PSS_HSCROLL_PACKET) payload);
          break;
        case KEY_DOWN_EVENT_MAGIC:
        case KEY_UP_EVENT_MAGIC:
          passthrough(input, (PNV_KEYBOARD_PACKET) payload);
          break;
        case UTF8_TEXT_EVENT_MAGIC:
          passthrough((PNV_UNICODE_PACKET) payload);
          break;
        case MULTI_CONTROLLER_MAGIC_GEN5:
          passthrough(input, (PNV_MULTI_CONTROLLER_PACKET) payload);
          break;
        case SS_TOUCH_MAGIC:
          passthrough(input, (PSS_TOUCH_PACKET) payload);
          break;
        case SS_PEN_MAGIC:
          passthrough(input, (PSS_PEN_PACKET) payload);
          break;
        case SS_CONTROLLER_ARRIVAL_MAGIC:
          passthrough(input, (PSS_CONTROLLER_ARRIVAL_PACKET) payload);
          break;
        case SS_CONTROLLER_TOUCH_MAGIC:
          passthrough(input, (PSS_CONTROLLER_TOUCH_PACKET) payload);
          break;
        case SS_CONTROLLER_MOTION_MAGIC:
          passthrough(input, (PSS_CONTROLLER_MOTION_PACKET) payload);
          break;
        case SS_CONTROLLER_BATTERY_MAGIC:
          passthrough(input, (PSS_CONTROLLER_BATTERY_PACKET) payload);
          break;
      }
    }

    if (has_entry) {
      complete_projected_hold_transition(input, entry);
      {
        std::lock_guard<std::mutex> lg(input->input_queue_lock);
        complete_controller_transition(
          input->controller_projection,
          entry.controller_transition,
          entry.controller_transition.controller_number >= 0 &&
            static_cast<std::size_t>(entry.controller_transition.controller_number) < input->controller_attached.size() ?
            input->controller_attached[static_cast<std::size_t>(entry.controller_transition.controller_number)] :
            false
        );
      }
    }

    if (right_button_down_in_flight || touch_packet_in_flight || pen_packet_in_flight) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (right_button_down_in_flight) {
        input->right_button_down_in_flight = false;
      }
      if (touch_packet_in_flight) {
        input->has_in_flight_touch_packet = false;
      }
      if (pen_packet_in_flight) {
        input->has_in_flight_pen_packet = false;
      }
    }

    if (!more) {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      if (input->input_queue.empty() && input->reconcile_after_drain) {
        apply_deferred_controller_lifecycle_locked(*input);
        input->reconcile_after_drain = false;
        deferred_reconcile_after_dispatch = true;
      }
    }

    if (more) {
      if (!test_suppress_input_scheduling) {
        task_pool.push(passthrough_next_message, input);
      }
    } else if (start_deferred_reconcile || deferred_reconcile_after_dispatch) {
      if (!test_suppress_input_scheduling) {
        reconcile_input(input);
      }
    }
  }

  /**
   * @brief Validate an input packet's header, declared length, and type-specific minimum size.
   * @param input_data Raw input packet bytes.
   * @return True if the packet is well-formed and safe to cast to its typed struct.
   */
  bool valid_packet(const std::vector<std::uint8_t> &input_data) {
    if (input_data.size() < sizeof(NV_INPUT_HEADER)) {
      return false;
    }

    NV_INPUT_HEADER header;
    std::memcpy(&header, input_data.data(), sizeof(header));

    const auto declared_size = static_cast<std::size_t>(util::endian::big(header.size));
    if (declared_size != input_data.size() - sizeof(std::uint32_t)) {
      return false;
    }

    switch (util::endian::little(header.magic)) {
      case MOUSE_MOVE_REL_MAGIC_GEN5:
        return input_data.size() >= sizeof(NV_REL_MOUSE_MOVE_PACKET);
      case MOUSE_MOVE_ABS_MAGIC: {
        if (input_data.size() < sizeof(NV_ABS_MOUSE_MOVE_PACKET)) {
          return false;
        }
        NV_ABS_MOUSE_MOVE_PACKET packet;
        std::memcpy(&packet, input_data.data(), sizeof(packet));
        return util::endian::big(packet.width) > 0 && util::endian::big(packet.height) > 0;
      }
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        return input_data.size() >= sizeof(NV_MOUSE_BUTTON_PACKET);
      case SCROLL_MAGIC_GEN5:
        return input_data.size() >= sizeof(NV_SCROLL_PACKET);
      case SS_HSCROLL_MAGIC:
        return input_data.size() >= sizeof(SS_HSCROLL_PACKET);
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
        return input_data.size() >= sizeof(NV_KEYBOARD_PACKET);
      case UTF8_TEXT_EVENT_MAGIC:
        // UTF-8 text packets are variable length; the exact-size check above bounds the text.
        return true;
      case MULTI_CONTROLLER_MAGIC_GEN5:
        return input_data.size() >= sizeof(NV_MULTI_CONTROLLER_PACKET);
      case SS_TOUCH_MAGIC:
        return input_data.size() >= sizeof(SS_TOUCH_PACKET);
      case SS_PEN_MAGIC:
        return input_data.size() >= sizeof(SS_PEN_PACKET);
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        return input_data.size() >= sizeof(SS_CONTROLLER_ARRIVAL_PACKET);
      case SS_CONTROLLER_TOUCH_MAGIC:
        return input_data.size() >= sizeof(SS_CONTROLLER_TOUCH_PACKET);
      case SS_CONTROLLER_MOTION_MAGIC:
        return input_data.size() >= sizeof(SS_CONTROLLER_MOTION_PACKET);
      case SS_CONTROLLER_BATTERY_MAGIC:
        return input_data.size() >= sizeof(SS_CONTROLLER_BATTERY_PACKET);
      default:
        return false;
    }
  }

  /**
   * @brief Validate a validated controller packet's controller number bounds.
   * @param input The input context whose gamepad slots define the valid range.
   * @param incoming_magic Host-order input magic.
   * @param input_data Raw input packet bytes already accepted by valid_packet().
   * @return True if the packet is not a controller packet or its controller number is in range.
   */
  bool valid_controller_packet(const input_t &input, std::uint32_t incoming_magic, const std::vector<std::uint8_t> &input_data) {
    int controller_number = -1;
    switch (incoming_magic) {
      case MULTI_CONTROLLER_MAGIC_GEN5:
        controller_number = reinterpret_cast<const NV_MULTI_CONTROLLER_PACKET *>(input_data.data())->controllerNumber;
        break;
      case SS_CONTROLLER_ARRIVAL_MAGIC:
        controller_number = reinterpret_cast<const SS_CONTROLLER_ARRIVAL_PACKET *>(input_data.data())->controllerNumber;
        break;
      case SS_CONTROLLER_TOUCH_MAGIC:
        controller_number = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data())->controllerNumber;
        break;
      case SS_CONTROLLER_MOTION_MAGIC:
        controller_number = reinterpret_cast<const SS_CONTROLLER_MOTION_PACKET *>(input_data.data())->controllerNumber;
        break;
      case SS_CONTROLLER_BATTERY_MAGIC:
        controller_number = reinterpret_cast<const SS_CONTROLLER_BATTERY_PACKET *>(input_data.data())->controllerNumber;
        break;
      default:
        return true;
    }
    return controller_number >= 0 &&
           static_cast<std::size_t>(controller_number) < input.gamepads.size();
  }

  /**
   * @brief Called on the control stream thread to queue an input message.
   * @param input The input context pointer.
   * @param input_data The input message.
   */
  void passthrough(std::shared_ptr<input_t> &input, std::vector<std::uint8_t> &&input_data, const crypto::PERM& permission) {
    // No input permissions at all
    if (!(permission & crypto::PERM::_all_inputs)) {
      return;
    }

    if (!valid_packet(input_data)) {
      BOOST_LOG(warning) << "Dropping invalid input packet ["sv << input_data.size() << " bytes]"sv;
      return;
    }

    const auto *header = reinterpret_cast<const NV_INPUT_HEADER *>(input_data.data());
    const auto incoming_magic = util::endian::little(header->magic);

    if (incoming_magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 ||
        incoming_magic == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5) {
      const auto *mouse_button = reinterpret_cast<const NV_MOUSE_BUTTON_PACKET *>(input_data.data());
      const auto button = util::endian::big(mouse_button->button);
      if (button < BUTTON_LEFT || button > BUTTON_X2) {
        BOOST_LOG(warning) << "Dropping input packet with invalid mouse button ["sv << button << ']';
        return;
      }
    }

    if (!valid_controller_packet(*input, incoming_magic, input_data)) {
      BOOST_LOG(warning) << "Dropping controller input packet with invalid controller number"sv;
      return;
    }

    // Filter disabled input before admission so ignored packets cannot trigger
    // queue overflow recovery or reconciliation.
    switch (incoming_magic) {
      case MULTI_CONTROLLER_MAGIC_GEN5:
      case SS_CONTROLLER_ARRIVAL_MAGIC:
      case SS_CONTROLLER_TOUCH_MAGIC:
      case SS_CONTROLLER_MOTION_MAGIC:
      case SS_CONTROLLER_BATTERY_MAGIC:
        if (!config::input.controller) {
          return;
        }
        break;
      case KEY_DOWN_EVENT_MAGIC:
      case KEY_UP_EVENT_MAGIC:
      case UTF8_TEXT_EVENT_MAGIC:
        if (!config::input.keyboard) {
          return;
        }
        break;
      case MOUSE_MOVE_REL_MAGIC_GEN5:
      case MOUSE_MOVE_ABS_MAGIC:
      case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
      case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
      case SCROLL_MAGIC_GEN5:
      case SS_HSCROLL_MAGIC:
      case SS_TOUCH_MAGIC:
      case SS_PEN_MAGIC:
        if (!config::input.mouse) {
          return;
        }
        break;
      default:
        return;
    }

    // Have some input permission
    // Otherwise have all input permission
    if ((permission & crypto::PERM::_all_inputs) != crypto::PERM::_all_inputs) {
      // Check permission
      switch (incoming_magic) {
        case MULTI_CONTROLLER_MAGIC_GEN5:
        case SS_CONTROLLER_ARRIVAL_MAGIC:
        case SS_CONTROLLER_TOUCH_MAGIC:
        case SS_CONTROLLER_MOTION_MAGIC:
        case SS_CONTROLLER_BATTERY_MAGIC:
          if (!(permission & crypto::PERM::input_controller)) {
            return;
          } else {
            break;
          }
        case MOUSE_MOVE_REL_MAGIC_GEN5:
        case MOUSE_MOVE_ABS_MAGIC:
        case MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5:
        case MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5:
        case SCROLL_MAGIC_GEN5:
        case SS_HSCROLL_MAGIC:
          if (!(permission & crypto::PERM::input_mouse)) {
            return;
          } else {
            break;
          }
        case KEY_DOWN_EVENT_MAGIC:
        case KEY_UP_EVENT_MAGIC:
        case UTF8_TEXT_EVENT_MAGIC:
          if (!(permission & crypto::PERM::input_kbd)) {
            return;
          } else {
            break;
          }
        case SS_TOUCH_MAGIC:
          if (!(permission & crypto::PERM::input_touch)) {
            return;
          } else {
            break;
          }
        case SS_PEN_MAGIC:
          if (!(permission & crypto::PERM::input_pen)) {
            return;
          } else {
            break;
          }
        default:
          // Unknown input event
          return;
      }
    }

    // Drop packets the active backend cannot represent before admission so
    // unsupported input cannot fill the queue and trigger overflow recovery.
    if (incoming_magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5 ||
        incoming_magic == MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5) {
      const auto *mouse_button = reinterpret_cast<const NV_MOUSE_BUTTON_PACKET *>(input_data.data());
      const auto button = util::endian::big(mouse_button->button);
      if (!platf::mouse_button_supported(button)) {
        BOOST_LOG(debug) << "Dropping mouse button unsupported by platform backend ["sv << button << ']';
        return;
      }
    } else if (incoming_magic == KEY_DOWN_EVENT_MAGIC || incoming_magic == KEY_UP_EVENT_MAGIC) {
      const auto *keyboard = reinterpret_cast<const NV_KEYBOARD_PACKET *>(input_data.data());
      const auto keyCode = keyboard->keyCode & 0x00FF;
      const auto host_key = static_cast<uint16_t>(map_keycode(static_cast<short>(keyCode)));
      if (!platf::keyboard_key_identity(host_key, keyboard->flags)) {
        // A key-down for a client shortcut key can still be consumed by
        // apply_shortcut() using the incoming keyCode even when the mapped host
        // key is unavailable. Keep it only when the shortcut modifiers will be
        // active at dispatch; otherwise it is ignored and safe to drop.
        bool shortcut_key_down = false;
        if (incoming_magic == KEY_DOWN_EVENT_MAGIC &&
            is_shortcut_key(static_cast<short>(keyCode))) {
          std::lock_guard<std::mutex> lg(input->input_queue_lock);
          shortcut_key_down = pending_shortcut_flags_locked(*input) == input_t::SHORTCUT;
        }
        if (!shortcut_key_down) {
          BOOST_LOG(debug) << "Dropping keyboard packet unsupported by platform backend ["sv
                           << util::hex(static_cast<std::uint8_t>(keyCode)).to_string_view() << ']';
          return;
        }
      }
    } else if (incoming_magic == SS_TOUCH_MAGIC) {
      const auto *touch_packet = reinterpret_cast<const SS_TOUCH_PACKET *>(input_data.data());
      switch (touch_packet->eventType) {
        case LI_TOUCH_EVENT_DOWN:
        case LI_TOUCH_EVENT_MOVE:
        case LI_TOUCH_EVENT_HOVER:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_CANCEL_ALL:
          if (!(input->platform_capabilities & platf::platform_caps::pen_touch)) {
            BOOST_LOG(debug) << "Dropping contact input unsupported by platform backend"sv;
            return;
          }
          break;
        default:
          BOOST_LOG(warning) << "Dropping touch packet with invalid event type ["sv << touch_packet->eventType << ']';
          return;
      }
    } else if (incoming_magic == SS_PEN_MAGIC) {
      const auto *pen_packet = reinterpret_cast<const SS_PEN_PACKET *>(input_data.data());
      switch (pen_packet->eventType) {
        case LI_TOUCH_EVENT_DOWN:
        case LI_TOUCH_EVENT_MOVE:
        case LI_TOUCH_EVENT_HOVER:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_CANCEL_ALL:
        case LI_TOUCH_EVENT_BUTTON_ONLY:
          if (!(input->platform_capabilities & platf::platform_caps::pen_touch)) {
            BOOST_LOG(debug) << "Dropping contact input unsupported by platform backend"sv;
            return;
          }
          break;
        default:
          BOOST_LOG(warning) << "Dropping pen packet with invalid event type ["sv << pen_packet->eventType << ']';
          return;
      }
    } else if (incoming_magic == SS_CONTROLLER_TOUCH_MAGIC) {
      const auto *touch_packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data());
      switch (touch_packet->eventType) {
        case LI_TOUCH_EVENT_DOWN:
        case LI_TOUCH_EVENT_MOVE:
        case LI_TOUCH_EVENT_HOVER:
        case LI_TOUCH_EVENT_HOVER_LEAVE:
        case LI_TOUCH_EVENT_UP:
        case LI_TOUCH_EVENT_CANCEL:
        case LI_TOUCH_EVENT_CANCEL_ALL:
        case LI_TOUCH_EVENT_BUTTON_ONLY:
          break;
        default:
          BOOST_LOG(warning) << "Dropping controller touch packet with invalid event type ["sv << touch_packet->eventType << ']';
          return;
      }
      if (!(input->platform_capabilities & platf::platform_caps::controller_touch)) {
        BOOST_LOG(debug) << "Dropping controller touch input unsupported by platform backend"sv;
        return;
      }
      if (touch_packet->controllerNumber >= input->gamepads.size()) {
        BOOST_LOG(warning) << "Dropping controller touch input with invalid controller number ["sv << touch_packet->controllerNumber << ']';
        return;
      }
    }

    const bool incoming_replaceable_motion = is_replaceable_motion(incoming_magic);
    const bool incoming_pointer_motion = is_pointer_motion(incoming_magic);
    const bool incoming_motion = incoming_pointer_motion || incoming_replaceable_motion;
    const bool incoming_button_down = incoming_magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5;

    bool schedule = false;
    bool rejected = false;
    bool report_drop = false;
    bool stale_button_drop = false;
    bool reset_pending_drop = false;
    std::size_t dropped_count = 0;
    auto note_dropped = [&]() {
      ++input->dropped_input_count;
      dropped_count = input->dropped_input_count;
      report_drop = dropped_count == 1 || dropped_count % DROPPED_INPUT_REPORT_INTERVAL == 0;
    };

    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      auto schedule_drain = [&]() {
        if (!input->drain_scheduled) {
          input->drain_scheduled = true;
          schedule = true;
        }
      };
      const std::uint64_t pointer_motion_sequence =
        incoming_pointer_motion ? ++input->next_pointer_motion_sequence : 0;
      const std::uint64_t pointer_motion_dropped_before =
        incoming_pointer_motion ? input->latest_dropped_pointer_motion_sequence : 0;
      auto mark_pointer_motion_dropped = [&]() {
        if (incoming_pointer_motion) {
          input->latest_dropped_pointer_motion_sequence =
            std::max(input->latest_dropped_pointer_motion_sequence, pointer_motion_sequence);
          input->pointer_motion_stale = true;
        }
      };

      auto make_queued_input = [&](std::vector<uint8_t> &&data) {
        queued_input_t entry {std::move(data), pointer_motion_sequence, pointer_motion_dropped_before};
        if (incoming_magic == MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5) {
          entry.pointer_motion_marker = input->next_pointer_motion_sequence;
        }
        classify_queued_input(entry);
        if (entry.hold_transition != hold_transition_e::NONE) {
          entry.hold_transition_seq = ++input->next_hold_transition_seq;
        }
        if (entry.controller_transition.controller_number >= 0) {
          entry.controller_transition = admit_controller_transition(
            input->controller_projection,
            entry.controller_transition.controller_number,
            entry.controller_transition.attached
          );
        }
        return entry;
      };
      auto admit_input = [&](std::vector<uint8_t> &&data) {
        auto entry = make_queued_input(std::move(data));
        record_projected_hold_transition(*input, entry);
        record_projected_contact_transition(*input, entry.data);
        input->input_queue.push_back(std::move(entry));
      };

      bool stable_unsupported_controller_touch = false;
      if (incoming_magic == SS_CONTROLLER_TOUCH_MAGIC) {
        const auto *touch_packet = reinterpret_cast<const SS_CONTROLLER_TOUCH_PACKET *>(input_data.data());
        const auto index = static_cast<std::size_t>(touch_packet->controllerNumber);
        const auto &pending = input->pending_controller[index];
        const auto &deferred = input->deferred_controller[index];
        const bool lifecycle_pending =
          pending.attach || pending.detach || pending.has_arrival ||
          deferred.attach || deferred.detach || deferred.has_arrival ||
          input->controller_attach_in_flight[index] ||
          input->controller_detach_in_flight[index] ||
          input->controller_snapshot_attach[index] ||
          has_queued_controller_lifecycle_locked(*input, touch_packet->controllerNumber);
        const auto pointer_id = util::endian::little(touch_packet->pointerId);
        const std::int64_t max_pointer = input->controller_touch_max_pointer_snapshot[index];
        const bool unsupported_pointer =
          touch_packet->eventType != LI_TOUCH_EVENT_CANCEL_ALL &&
          max_pointer >= 0 &&
          static_cast<std::uint64_t>(pointer_id) > static_cast<std::uint64_t>(max_pointer);
        const std::uint32_t event_mask = input->controller_touch_event_mask_snapshot[index];
        const bool unsupported_event =
          input->controller_touch_supported_snapshot[index] &&
          touch_packet->eventType < 32 &&
          (event_mask & (1u << touch_packet->eventType)) == 0;
        stable_unsupported_controller_touch =
          input->controller_attached[index] &&
          !lifecycle_pending &&
          (!input->controller_touch_supported_snapshot[index] || unsupported_pointer || unsupported_event);
      }

      if (stable_unsupported_controller_touch) {
        BOOST_LOG(debug) << "Dropping controller touch input unsupported by stable allocated gamepad"sv;
        rejected = true;
      } else if (input->teardown) {
        note_dropped();
        rejected = true;
        reset_pending_drop = true;
      } else if ((incoming_magic == SS_TOUCH_MAGIC && input->touch_cancel_pending) ||
                 (incoming_magic == SS_PEN_MAGIC && input->pen_cancel_pending)) {
        // The matching contact domain is awaiting cancellation; non-contact input
        // remains admissible while only contact cancellation is pending.
        rejected = true;
      } else if (input->reconcile_pending) {
        note_dropped();
        rejected = true;
        reset_pending_drop = true;
        mark_pointer_motion_dropped();
        if (input->reconcile_after_drain) {
          record_deferred_controller_lifecycle(*input, input_data);
        } else {
          record_controller_lifecycle(*input, input_data);
        }
      } else if (incoming_button_down && input->pointer_motion_stale) {
        // Do not click at a stale pointer position after a dropped motion. Button-up
        // remains admissible, and accepted motion restores fresh pointer state.
        note_dropped();
        rejected = true;
        stale_button_drop = true;
      } else if (input->input_queue.size() < MAX_INPUT_QUEUE_DEPTH) {
        admit_input(std::move(input_data));
        schedule_drain();
      } else {
        bool admitted = false;

        if (incoming_replaceable_motion && !input->input_queue.empty()) {
          auto &queued = input->input_queue.back();
          auto *queued_payload = reinterpret_cast<PNV_INPUT_HEADER>(queued.data.data());
          auto *incoming_payload = reinterpret_cast<PNV_INPUT_HEADER>(input_data.data());
          if (is_replaceable_motion(util::endian::little(queued_payload->magic)) &&
              batch(queued_payload, incoming_payload) == batch_result_e::batched) {
            queued.pointer_motion_sequence = std::max(queued.pointer_motion_sequence, pointer_motion_sequence);
            queued.pointer_motion_dropped_before =
              std::max(queued.pointer_motion_dropped_before, pointer_motion_dropped_before);
            admitted = true;
          }
        }

        if (!admitted && compact_adjacent_motion(input->input_queue, INPUT_COMPACT_SCAN_LIMIT) > 0) {
          admit_input(std::move(input_data));
          admitted = true;
        }

        if (!admitted && incoming_magic == MULTI_CONTROLLER_MAGIC_GEN5 &&
            replace_controller_state(input->input_queue, input_data)) {
          admitted = true;
        }

        if (admitted) {
          schedule_drain();
        } else {
          note_dropped();
          rejected = true;
          if (incoming_motion) {
            mark_pointer_motion_dropped();
          } else if (incoming_magic == SS_CONTROLLER_BATTERY_MAGIC ||
                     incoming_magic == SCROLL_MAGIC_GEN5 ||
                     incoming_magic == SS_HSCROLL_MAGIC ||
                     incoming_magic == UTF8_TEXT_EVENT_MAGIC) {
            // Standalone battery, scroll, and Unicode events create no session-owned
            // holds and are safe to drop when the queue is full; they must not clear
            // queued input or trigger reconciliation.
          } else if (dropped_packet_changes_hold_locked(*input, input_data)) {
            // A non-motion hold transition was dropped. Preserve all admitted
            // packets and order recovery after that sequence drains so overflow
            // cleanup cannot undo admitted transitions or release held state
            // ahead of queued right-click protection.
            record_deferred_controller_lifecycle(*input, input_data);
            input->reconcile_pending = true;
            input->reconcile_after_drain = true;
            schedule_drain();
          }
        }
      }
    }

    if (report_drop) {
      if (reset_pending_drop) {
        BOOST_LOG(warning) << "Input reset pending; dropping input packets (total dropped: "sv
                           << dropped_count << ')';
      } else if (stale_button_drop) {
        BOOST_LOG(warning) << "Dropping pointer button-down while pointer motion is stale (total dropped: "sv
                           << dropped_count << ')';
      } else {
        BOOST_LOG(warning) << "Input queue is full; dropping motion or excess packets (total dropped: "sv
                           << dropped_count << ')';
      }
    }
    if (schedule && !test_suppress_input_scheduling) {
      task_pool.push(passthrough_next_message, input);
    }
    if (rejected) {
      return;
    }
  }

  void reset(std::shared_ptr<input_t> &input) {
    {
      std::lock_guard<std::mutex> lg(input->input_queue_lock);
      input->teardown = true;
      clear_deferred_right_click_locked(*input);
      collect_controller_lifecycle(*input, input->input_queue);
      for (auto &deferred : input->deferred_controller) {
        deferred = pending_controller_t {};
      }
      input->right_button_down_in_flight = false;
      input->has_in_flight_touch_packet = false;
      input->has_in_flight_pen_packet = false;
      mark_discarded_pointer_motion(input, input->input_queue);
      input->input_queue.clear();
      input->projected_held_keys.clear();
      input->projected_conditional_shortcut_keys.clear();
      input->projected_key_latest_seq.clear();
      input->projected_held_buttons.fill(false);
      input->projected_button_latest_seq.fill(0);
      input->controller_projection = controller_projection_t {};
      input->controller_touch_supported_snapshot.fill(false);
      input->controller_touch_max_pointer_snapshot.fill(-1);
      input->controller_touch_event_mask_snapshot.fill(0);
      input->controller_touch_pressure_snapshot.fill(false);
      input->projected_touch_contacts.clear();
      input->accepted_touch_contacts.clear();
      input->accepted_touch_active_contacts.clear();
      input->projected_pen_contact = false;
      input->projected_pen_buttons = 0;
      input->accepted_pen_contact = false;
      input->projected_controller_touch_contacts.clear();
      input->reconcile_pending = true;
      input->reconcile_after_drain = false;
      // Leave drain_scheduled for the pending drain task to clear after it
      // observes the empty queue; clearing it here could duplicate ownership.
    }

    // Ensure input is synchronous, by using the task_pool. Any pending drain task
    // now observes an empty queue; admissions wait until the release callback runs.
    reconcile_input(input);
  }

  class deinit_t: public platf::deinit_t {
  public:
    ~deinit_t() override {
      platf_input.reset();
    }
  };

  [[nodiscard]] std::unique_ptr<platf::deinit_t> init() {
    platf_input = platf::input();

    return std::make_unique<deinit_t>();
  }

  bool probe_gamepads() {
    auto input = static_cast<platf::input_t *>(platf_input.get());
    const auto gamepads = platf::supported_gamepads(input);
    for (auto &gamepad : gamepads) {
      if (gamepad.is_enabled && gamepad.name != "auto") {
        return false;
      }
    }
    return true;
  }

  std::shared_ptr<input_t> alloc(safe::mail_t mail) {
    auto input = std::make_shared<input_t>(
      mail->event<input::touch_port_t>(mail::touch_port),
      mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback)
    );

    // Workaround to ensure new frames will be captured when a client connects
    task_pool.pushDelayed([]() {
      platf::move_mouse(platf_input, 1, 1, 0);
      platf::move_mouse(platf_input, -1, -1, 0);
    },
                          100ms);

    return input;
  }
}  // namespace input
