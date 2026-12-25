/**
 * @file tests/unit/test_input_validation.cpp
 * @brief Validation of untrusted input packet headers and declared sizes.
 */
#include "../tests_common.h"

#include <moonlight-common-c/src/Input.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

#include <src/input.h>
#include <src/task_pool.h>
#include <src/utility.h>

namespace {
  template<typename T>
  std::vector<std::uint8_t> packet_from(const T &packet) {
    std::vector<std::uint8_t> data(sizeof(T));
    std::memcpy(data.data(), &packet, sizeof(T));
    return data;
  }

  template<typename T>
  std::vector<std::uint8_t> fixed_packet(std::uint32_t magic) {
    T packet {};
    packet.header.size = util::endian::big(static_cast<std::uint32_t>(sizeof(T) - sizeof(std::uint32_t)));
    packet.header.magic = util::endian::little(magic);
    return packet_from(packet);
  }

  std::vector<std::uint8_t> absolute_mouse_packet(std::uint16_t width, std::uint16_t height) {
    auto data = fixed_packet<NV_ABS_MOUSE_MOVE_PACKET>(MOUSE_MOVE_ABS_MAGIC);
    auto *packet = reinterpret_cast<NV_ABS_MOUSE_MOVE_PACKET *>(data.data());
    packet->width = util::endian::big(static_cast<decltype(packet->width)>(width));
    packet->height = util::endian::big(static_cast<decltype(packet->height)>(height));
    return data;
  }

  std::vector<std::uint8_t> controller_state_packet(short controller, short active_mask, short buttons, std::uint8_t left_trigger = 0, short buttons2 = 0) {
    auto data = fixed_packet<NV_MULTI_CONTROLLER_PACKET>(MULTI_CONTROLLER_MAGIC_GEN5);
    auto *packet = reinterpret_cast<NV_MULTI_CONTROLLER_PACKET *>(data.data());
    packet->controllerNumber = controller;
    packet->activeGamepadMask = active_mask;
    packet->buttonFlags = buttons;
    packet->buttonFlags2 = buttons2;
    packet->leftTrigger = left_trigger;
    return data;
  }
}  // namespace

TEST(InputPacketValidationTest, AcceptsValidTypedPackets) {
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_KEYBOARD_PACKET>(KEY_DOWN_EVENT_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_KEYBOARD_PACKET>(KEY_UP_EVENT_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_REL_MOUSE_MOVE_PACKET>(MOUSE_MOVE_REL_MAGIC_GEN5)));
  EXPECT_TRUE(input::valid_packet(absolute_mouse_packet(1920, 1080)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_MOUSE_BUTTON_PACKET>(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_MOUSE_BUTTON_PACKET>(MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_SCROLL_PACKET>(SCROLL_MAGIC_GEN5)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_HSCROLL_PACKET>(SS_HSCROLL_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<NV_MULTI_CONTROLLER_PACKET>(MULTI_CONTROLLER_MAGIC_GEN5)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_TOUCH_PACKET>(SS_TOUCH_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_PEN_PACKET>(SS_PEN_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_CONTROLLER_ARRIVAL_PACKET>(SS_CONTROLLER_ARRIVAL_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_CONTROLLER_TOUCH_PACKET>(SS_CONTROLLER_TOUCH_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_CONTROLLER_MOTION_PACKET>(SS_CONTROLLER_MOTION_MAGIC)));
  EXPECT_TRUE(input::valid_packet(fixed_packet<SS_CONTROLLER_BATTERY_PACKET>(SS_CONTROLLER_BATTERY_MAGIC)));
}

TEST(InputPacketValidationTest, RejectsZeroDimensionAbsoluteMousePackets) {
  EXPECT_FALSE(input::valid_packet(absolute_mouse_packet(0, 1080)));
  EXPECT_FALSE(input::valid_packet(absolute_mouse_packet(1920, 0)));
  EXPECT_FALSE(input::valid_packet(absolute_mouse_packet(0, 0)));
  EXPECT_TRUE(input::valid_packet(absolute_mouse_packet(1, 1)));
}

TEST(InputPacketValidationTest, AcceptsValidUtf8Packets) {
  // UTF-8 text packets are variable length: declared size is sizeof(magic) + text bytes.
  NV_INPUT_HEADER header {};
  header.magic = util::endian::little(static_cast<std::uint32_t>(UTF8_TEXT_EVENT_MAGIC));
  header.size = util::endian::big(static_cast<std::uint32_t>(sizeof(header.magic) + 1));

  std::vector<std::uint8_t> data(sizeof(header) + 1, 0);
  std::memcpy(data.data(), &header, sizeof(header));
  data.back() = 'A';
  EXPECT_TRUE(input::valid_packet(data));

  // An empty text payload is structurally valid (header + declared magic size).
  header.size = util::endian::big(static_cast<std::uint32_t>(sizeof(header.magic)));
  data.resize(sizeof(header));
  std::memcpy(data.data(), &header, sizeof(header));
  EXPECT_TRUE(input::valid_packet(data));
}

TEST(InputPacketValidationTest, RejectsTruncatedAndMismatchedPackets) {
  EXPECT_FALSE(input::valid_packet({}));
  EXPECT_FALSE(input::valid_packet(std::vector<std::uint8_t>(4, 0)));

  auto keyboard = fixed_packet<NV_KEYBOARD_PACKET>(KEY_DOWN_EVENT_MAGIC);
  {
    auto mismatched = keyboard;
    mismatched.pop_back();  // Declared size now exceeds the buffer.
    EXPECT_FALSE(input::valid_packet(mismatched));
  }
  {
    auto mismatched = keyboard;
    mismatched.push_back(0);  // Declared size is smaller than the buffer.
    EXPECT_FALSE(input::valid_packet(mismatched));
  }
  {
    // Header matches the buffer, but the typed struct is larger than the body.
    std::vector<std::uint8_t> short_keyboard(sizeof(NV_INPUT_HEADER) + 1, 0);
    NV_INPUT_HEADER header {};
    header.size = util::endian::big(static_cast<std::uint32_t>(short_keyboard.size() - sizeof(std::uint32_t)));
    header.magic = util::endian::little(static_cast<std::uint32_t>(KEY_DOWN_EVENT_MAGIC));
    std::memcpy(short_keyboard.data(), &header, sizeof(header));
    EXPECT_FALSE(input::valid_packet(short_keyboard));
  }
  {
    auto unknown = fixed_packet<NV_KEYBOARD_PACKET>(0x12345678);
    EXPECT_FALSE(input::valid_packet(unknown));
  }
}

TEST(PlatformMouseButtonSupportTest, MatchesBackendCapabilities) {
  EXPECT_TRUE(platf::mouse_button_supported(1));
  EXPECT_TRUE(platf::mouse_button_supported(2));
  EXPECT_TRUE(platf::mouse_button_supported(3));
#ifdef __APPLE__
  EXPECT_FALSE(platf::mouse_button_supported(4));
  EXPECT_FALSE(platf::mouse_button_supported(5));
#else
  EXPECT_TRUE(platf::mouse_button_supported(4));
  EXPECT_TRUE(platf::mouse_button_supported(5));
#endif
  EXPECT_FALSE(platf::mouse_button_supported(0));
  EXPECT_FALSE(platf::mouse_button_supported(6));
}

TEST(PlatformKeyboardIdentityTest, MapsAliasesToBackendKeyIdentity) {
  constexpr uint16_t right_windows = 0x5C;
  constexpr uint16_t apps = 0x5D;
  const auto right_windows_identity = platf::keyboard_key_identity(right_windows);
  const auto apps_identity = platf::keyboard_key_identity(apps);
#ifdef __APPLE__
  ASSERT_TRUE(right_windows_identity.has_value());
  ASSERT_TRUE(apps_identity.has_value());
  EXPECT_EQ(*right_windows_identity, *apps_identity);
  EXPECT_FALSE(platf::keyboard_key_identity(0x13).has_value());
#elif defined(_WIN32)
  ASSERT_TRUE(right_windows_identity.has_value());
  ASSERT_TRUE(apps_identity.has_value());
  EXPECT_NE(*right_windows_identity, *apps_identity);
#else
  ASSERT_TRUE(right_windows_identity.has_value());
  ASSERT_TRUE(apps_identity.has_value());
  EXPECT_EQ(*right_windows_identity, right_windows);
  EXPECT_EQ(*apps_identity, apps);
#endif
  EXPECT_EQ(platf::keyboard_ownership_flags(right_windows, 0x01), 0);
}

TEST(PlatformKeyboardIdentityTest, SharesEquivalentModifierKeys) {
  const auto generic_shift = platf::keyboard_key_identity(0x10);
  const auto left_shift = platf::keyboard_key_identity(0xA0);
  const auto right_shift = platf::keyboard_key_identity(0xA1);
  ASSERT_TRUE(generic_shift.has_value());
  ASSERT_TRUE(left_shift.has_value());
  ASSERT_TRUE(right_shift.has_value());
  EXPECT_EQ(*generic_shift, *left_shift);
  EXPECT_NE(*left_shift, *right_shift);

  const auto generic_ctrl = platf::keyboard_key_identity(0x11);
  const auto left_ctrl = platf::keyboard_key_identity(0xA2);
  const auto right_ctrl = platf::keyboard_key_identity(0xA3);
  const auto generic_alt = platf::keyboard_key_identity(0x12);
  const auto left_alt = platf::keyboard_key_identity(0xA4);
  const auto right_alt = platf::keyboard_key_identity(0xA5);
  ASSERT_TRUE(generic_ctrl.has_value());
  ASSERT_TRUE(left_ctrl.has_value());
  ASSERT_TRUE(right_ctrl.has_value());
  ASSERT_TRUE(generic_alt.has_value());
  ASSERT_TRUE(left_alt.has_value());
  ASSERT_TRUE(right_alt.has_value());
  EXPECT_EQ(*generic_ctrl, *left_ctrl);
  EXPECT_NE(*left_ctrl, *right_ctrl);
  EXPECT_EQ(*generic_alt, *left_alt);
  EXPECT_NE(*left_alt, *right_alt);

#ifdef _WIN32
  // Virtual-key events must remain distinct from scan-code events.
  const auto pause_vk = platf::keyboard_key_identity(0x13);
  const auto r_scan = platf::keyboard_key_identity(0x52);
  ASSERT_TRUE(pause_vk.has_value());
  ASSERT_TRUE(r_scan.has_value());
  EXPECT_NE(*pause_vk, *r_scan);

  // Extended and non-extended scan codes must remain distinct.
  const auto up_extended = platf::keyboard_key_identity(0x26);
  const auto keypad8 = platf::keyboard_key_identity(0x68);
  ASSERT_TRUE(up_extended.has_value());
  ASSERT_TRUE(keypad8.has_value());
  EXPECT_NE(*up_extended, *keypad8);
#endif

#ifdef __linux__
  // Keys absent from the Linux inputtino keyboard map must not be reported as supported.
  EXPECT_TRUE(platf::keyboard_key_identity(0x41).has_value());
  EXPECT_FALSE(platf::keyboard_key_identity(0xAF).has_value());
#endif
}

TEST(TaskPoolFairPromotionTest, ReadyTasksRunBeforeDueTimersWithoutStarvation) {
  task_pool_util::TaskPool pool;
  std::vector<int> order;

  pool.push([&]() {
    order.push_back(1);
    pool.push([&]() { order.push_back(3); });
  });
  pool.pushDelayed([&]() { order.push_back(2); }, std::chrono::milliseconds(-1));

  while (auto task = pool.pop()) {
    (*task)->run();
  }

  ASSERT_EQ(order.size(), 3u);
  EXPECT_EQ(order[0], 1);
  EXPECT_EQ(order[1], 2);
  EXPECT_EQ(order[2], 3);
}

TEST(TaskPoolPromotedTimerTest, CancelsPromotedTimer) {
  task_pool_util::TaskPool pool;
  bool ready_ran = false;
  bool timer_ran = false;

  pool.push([&]() { ready_ran = true; });
  auto timer = pool.pushDelayed([&]() { timer_ran = true; }, std::chrono::milliseconds(-1));

  auto ready = pool.pop();  // Promotes the overdue timer into the ready queue.
  ASSERT_TRUE(ready.has_value());
  (*ready)->run();
  EXPECT_TRUE(ready_ran);

  EXPECT_TRUE(pool.cancel(timer.task_id));

  while (auto task = pool.pop()) {
    (*task)->run();
  }
  EXPECT_FALSE(timer_ran);
}

TEST(TaskPoolStableHandleTest, StaleHandleDoesNotCancelUnrelatedReadyTask) {
  task_pool_util::TaskPool pool;
  bool timer_ran = false;
  bool ready_ran = false;

  auto timer = pool.pushDelayed([&]() { timer_ran = true; }, std::chrono::milliseconds(-1));
  auto completed = pool.pop();
  ASSERT_TRUE(completed.has_value());
  (*completed)->run();
  EXPECT_TRUE(timer_ran);

  pool.push([&]() { ready_ran = true; });
  pool.delay(timer.task_id, std::chrono::seconds(60));
  EXPECT_FALSE(pool.cancel(timer.task_id));
  EXPECT_FALSE(pool.pop(timer.task_id).has_value());

  auto ready = pool.pop();
  ASSERT_TRUE(ready.has_value());
  (*ready)->run();
  EXPECT_TRUE(ready_ran);
}

TEST(TaskPoolStableHandleTest, LiveAndNewTimerHandlesRemainDistinctAndCancellable) {
  task_pool_util::TaskPool pool;
  int ran = 0;

  auto first = pool.pushDelayed([&]() { ++ran; }, std::chrono::milliseconds(-1));
  auto completed = pool.pop();
  ASSERT_TRUE(completed.has_value());
  (*completed)->run();
  EXPECT_EQ(ran, 1);

  auto second = pool.pushDelayed([&]() { ++ran; }, std::chrono::seconds(60));
  EXPECT_NE(first.task_id, second.task_id);
  EXPECT_TRUE(pool.cancel(second.task_id));
  EXPECT_FALSE(pool.cancel(first.task_id));
  EXPECT_FALSE(pool.cancel(second.task_id));
  EXPECT_FALSE(pool.pop().has_value());
}

TEST(InputOverflowPriorityTest, ReplacesOnlyNewestCompatibleControllerState) {
  const auto controller_state = controller_state_packet(0, 1, 0, 1);
  const auto newer_trigger = controller_state_packet(0, 1, 0, 2);
  EXPECT_TRUE(input::can_replace_controller_state(controller_state, newer_trigger));

  // Differing identity or button state must stay distinct.
  EXPECT_FALSE(input::can_replace_controller_state(controller_state_packet(0, 1, 0x1000, 1), newer_trigger));
  EXPECT_FALSE(input::can_replace_controller_state(controller_state_packet(0, 2, 0, 1), newer_trigger));
  EXPECT_FALSE(input::can_replace_controller_state(controller_state_packet(1, 1, 0, 1), newer_trigger));
  EXPECT_FALSE(input::can_replace_controller_state(controller_state_packet(0, 1, 0, 1, 0x4000), newer_trigger));

  // Intervening non-controller-state packets must block replacement to preserve ordering.
  const auto mouse_move = fixed_packet<NV_REL_MOUSE_MOVE_PACKET>(MOUSE_MOVE_REL_MAGIC_GEN5);
  EXPECT_FALSE(input::can_replace_controller_state(mouse_move, newer_trigger));
  const auto arrival = fixed_packet<SS_CONTROLLER_ARRIVAL_PACKET>(SS_CONTROLLER_ARRIVAL_MAGIC);
  EXPECT_FALSE(input::can_replace_controller_state(arrival, newer_trigger));
}

TEST(InputOverflowPriorityTest, ControllerAllocationFailureFullQueuePreservesKeyHold) {
  const auto result = input::run_controller_overflow_regression();
  EXPECT_TRUE(result.queue_was_full);
  EXPECT_TRUE(result.arrival_failure_projected);
  EXPECT_TRUE(result.replacement_preserved_sequence);
  EXPECT_TRUE(result.batching_preserved_sequence);
  EXPECT_TRUE(result.allocation_failure_projected);
  EXPECT_FALSE(result.reconciliation_requested);
  EXPECT_TRUE(result.held_key_retained);
  EXPECT_TRUE(result.key_repeat_retained);
  EXPECT_TRUE(result.unsupported_controller_touch_pointer_dropped);
  EXPECT_TRUE(result.detach_rebuild_preserved_queued_controller_touch);
  EXPECT_TRUE(result.shortcut_key_drop_noop);
  EXPECT_TRUE(result.shortcut_consumed_not_modifier_hold);
  EXPECT_TRUE(result.shortcut_conditional_release_reconciles);
  EXPECT_TRUE(result.shortcut_consumed_conditional_cleared);
  EXPECT_TRUE(result.shortcut_conditional_ordinary_hold_projected);
  EXPECT_TRUE(result.unsupported_controller_touch_event_dropped);
  EXPECT_TRUE(result.unmapped_controller_touch_release_noop);
  EXPECT_TRUE(result.projected_controller_touch_release_reconciles);
  EXPECT_TRUE(result.pressure_driven_controller_touch_classified);
}

TEST(InputOverflowPriorityTest, ObsoletePendingModifierCleanupDoesNotSuppressSyntheticModifier) {
  const auto result = input::run_modifier_pending_regression();
  EXPECT_TRUE(result.obsolete_pending_not_suppressing);
  EXPECT_TRUE(result.current_pending_suppressing);
}

TEST(InputOverflowPriorityTest, TouchRejectionProjectionPreservesQueuedDown) {
  const auto result = input::run_touch_projection_regression();
  EXPECT_TRUE(result.rejected_new_contact_removed);
  EXPECT_TRUE(result.accepted_contact_preserved_on_failed_move);
  EXPECT_TRUE(result.later_queued_down_preserved);
  EXPECT_TRUE(result.accepted_contacts_bounded);
  EXPECT_TRUE(result.backend_cancel_cleared_accepted);
  EXPECT_TRUE(result.backend_cancel_cleared_stale_projected);
  EXPECT_TRUE(result.backend_cancel_preserved_queued_transition);
  EXPECT_TRUE(result.failure_correction_projection_capped);
  EXPECT_TRUE(result.capped_accepted_move_noop);
  EXPECT_TRUE(result.unknown_touch_event_dropped);
  EXPECT_TRUE(result.invalid_pen_event_dropped);
  EXPECT_TRUE(result.invalid_controller_touch_event_dropped);
  EXPECT_TRUE(result.pen_up_buttons_preserved_for_recovery);
  EXPECT_TRUE(result.idle_cancel_noop);
  EXPECT_TRUE(result.unknown_touch_release_noop);
  EXPECT_TRUE(result.full_projection_touch_release_reconciles);
  EXPECT_TRUE(result.pen_hover_projection_matches_backend);
  EXPECT_TRUE(result.pen_hover_cancel_matches_backend);
  if (platf::pen_event_retains_contact(LI_TOUCH_EVENT_DOWN)) {
    EXPECT_TRUE(result.pen_contact_cancel_recovery_preserved);
  }
  EXPECT_TRUE(result.pen_button_cancel_recovery_preserved);
  EXPECT_TRUE(result.queued_touch_release_resolves_cancel);
  EXPECT_TRUE(result.queued_touch_release_resolves_pointer);
  EXPECT_TRUE(result.queued_pen_release_resolves_cancel);
  EXPECT_TRUE(result.failed_absent_pointer_release_not_terminal);
  EXPECT_TRUE(result.failed_accepted_pointer_release_terminal);
  EXPECT_TRUE(result.failed_cancel_all_terminal);
}

TEST(InputOverflowPriorityTest, ClassifiesOnlyContinuousMotionAsReplaceable) {
  EXPECT_TRUE(input::is_replaceable_motion(MOUSE_MOVE_ABS_MAGIC));
  EXPECT_TRUE(input::is_replaceable_motion(SS_CONTROLLER_MOTION_MAGIC));

  EXPECT_FALSE(input::is_replaceable_motion(MOUSE_MOVE_REL_MAGIC_GEN5));
  EXPECT_FALSE(input::is_replaceable_motion(KEY_DOWN_EVENT_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(KEY_UP_EVENT_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(UTF8_TEXT_EVENT_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5));
  EXPECT_FALSE(input::is_replaceable_motion(MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5));
  EXPECT_FALSE(input::is_replaceable_motion(SCROLL_MAGIC_GEN5));
  EXPECT_FALSE(input::is_replaceable_motion(SS_HSCROLL_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(MULTI_CONTROLLER_MAGIC_GEN5));
  EXPECT_FALSE(input::is_replaceable_motion(SS_TOUCH_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(SS_PEN_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(SS_CONTROLLER_ARRIVAL_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(SS_CONTROLLER_TOUCH_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(SS_CONTROLLER_BATTERY_MAGIC));
  EXPECT_FALSE(input::is_replaceable_motion(0x12345678));
}
