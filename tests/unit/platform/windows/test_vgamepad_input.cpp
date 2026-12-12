/**
 * @file tests/unit/platform/windows/test_vgamepad_input.cpp
 * @brief Tests for the libvirtualgamepad backend's driver-free translation helpers.
 */

// test includes
#include "../../../tests_common.h"

#ifdef _WIN32
  // standard includes
  #include <algorithm>
  #include <cmath>
  #include <cstring>
  #include <limits>

  // local includes
  #include <src/platform/windows/vgamepad_input.h>

namespace {
  /**
   * @brief Every profile the driver can create.
   */
  const lvg::profile_mask_t all_profiles = lvg::profile_bit(lvg::profile::xbox_one) | lvg::profile_bit(lvg::profile::xbox_series) |
                                           lvg::profile_bit(lvg::profile::dualshock_4) | lvg::profile_bit(lvg::profile::dualsense) |
                                           lvg::profile_bit(lvg::profile::switch_pro) | lvg::profile_bit(lvg::profile::steam_controller);

  /**
   * @brief Choose a profile for a client controller with automatic selection.
   *
   * @param type Client-reported controller type.
   * @param capabilities Client-reported capabilities.
   * @param available Driver profile mask.
   * @return Chosen driver profile.
   */
  lvg::profile auto_profile(const std::uint8_t type, const std::uint16_t capabilities = 0, const lvg::profile_mask_t available = all_profiles) {
    const platf::gamepad_arrival_t metadata {type, capabilities, 0};
    return platf::vgamepad::select_profile("auto", metadata, true, true, available)->profile;
  }

  /**
   * @brief Build a feedback event carrying a payload.
   *
   * @tparam T Payload type.
   * @param type Feedback type.
   * @param payload Payload.
   * @return Feedback event.
   */
  template<typename T>
  lvg::feedback_event make_event(const lvg::feedback_type type, const T &payload) {
    lvg::feedback_event event {};
    event.type = type;
    event.payload_size = sizeof(T);
    std::memcpy(event.payload, &payload, sizeof(T));
    return event;
  }
}  // namespace

TEST(VgamepadProfileTest, MapsSunshineNamesToDriverProfiles) {
  using platf::vgamepad::profile_for_name;
  EXPECT_EQ(profile_for_name("x360"), lvg::profile::xbox_series);
  EXPECT_EQ(profile_for_name("xseries"), lvg::profile::xbox_series);
  EXPECT_EQ(profile_for_name("xone"), lvg::profile::xbox_one);
  EXPECT_EQ(profile_for_name("ds4"), lvg::profile::dualshock_4);
  EXPECT_EQ(profile_for_name("ds5"), lvg::profile::dualsense);
  EXPECT_EQ(profile_for_name("switch"), lvg::profile::switch_pro);
  EXPECT_FALSE(profile_for_name("generic").has_value());
  EXPECT_FALSE(profile_for_name("auto").has_value());
}

TEST(VgamepadProfileTest, AutoSelectsByClientReportedType) {
  EXPECT_EQ(auto_profile(LI_CTYPE_PS), lvg::profile::dualsense);
  EXPECT_EQ(auto_profile(LI_CTYPE_NINTENDO), lvg::profile::switch_pro);
  EXPECT_EQ(auto_profile(LI_CTYPE_STEAM), lvg::profile::steam_controller);
  EXPECT_EQ(auto_profile(LI_CTYPE_XBOX), lvg::profile::xbox_series);
  EXPECT_EQ(auto_profile(LI_CTYPE_UNKNOWN), lvg::profile::xbox_series);
}

TEST(VgamepadProfileTest, MapsClientReportedModelsToDriverProfiles) {
  using platf::gamepad_model_t;
  using platf::vgamepad::profile_for_model;
  const auto model = [](const std::uint8_t type, const gamepad_model_t reported) {
    return profile_for_model(platf::gamepad_arrival_t {type, 0, 0, reported});
  };
  EXPECT_EQ(model(LI_CTYPE_XBOX, gamepad_model_t::xbox_360), lvg::profile::xbox_series);
  EXPECT_EQ(model(LI_CTYPE_XBOX, gamepad_model_t::xbox_one), lvg::profile::xbox_one);
  EXPECT_EQ(model(LI_CTYPE_XBOX, gamepad_model_t::xbox_series), lvg::profile::xbox_series);
  EXPECT_EQ(model(LI_CTYPE_PS, gamepad_model_t::dualshock4), lvg::profile::dualshock_4);
  EXPECT_EQ(model(LI_CTYPE_PS, gamepad_model_t::dualsense), lvg::profile::dualsense);
  EXPECT_EQ(model(LI_CTYPE_NINTENDO, gamepad_model_t::switch_pro), lvg::profile::switch_pro);
  EXPECT_FALSE(model(LI_CTYPE_PS, gamepad_model_t::unspecified).has_value());
  EXPECT_FALSE(model(LI_CTYPE_XBOX, gamepad_model_t::dualshock4).has_value());
  EXPECT_FALSE(model(LI_CTYPE_PS, gamepad_model_t::xbox_one).has_value());
  EXPECT_FALSE(model(LI_CTYPE_PS, gamepad_model_t::switch_pro).has_value());
  EXPECT_FALSE(model(LI_CTYPE_NINTENDO, gamepad_model_t::dualsense).has_value());
  EXPECT_FALSE(model(LI_CTYPE_UNKNOWN, static_cast<gamepad_model_t>(15)).has_value());
}

TEST(VgamepadProfileTest, AutoPrefersTheClientReportedModelOverItsFamily) {
  const platf::gamepad_arrival_t dualshock {LI_CTYPE_PS, 0, 0, platf::gamepad_model_t::dualshock4};
  const auto choice = platf::vgamepad::select_profile("auto", dualshock, true, true, all_profiles);
  ASSERT_TRUE(choice.has_value());
  EXPECT_EQ(choice->profile, lvg::profile::dualshock_4);
  EXPECT_EQ(choice->reason, "auto-selected by client-reported model");

  const platf::gamepad_arrival_t xbox_one {LI_CTYPE_XBOX, 0, 0, platf::gamepad_model_t::xbox_one};
  EXPECT_EQ(platf::vgamepad::select_profile("auto", xbox_one, true, true, all_profiles)->profile, lvg::profile::xbox_one);

  // A model from another family is ignored and the family decides.
  const platf::gamepad_arrival_t mismatched {LI_CTYPE_PS, 0, 0, platf::gamepad_model_t::xbox_one};
  EXPECT_EQ(platf::vgamepad::select_profile("auto", mismatched, true, true, all_profiles)->profile, lvg::profile::dualsense);

  // A manual selection still wins over the reported model.
  EXPECT_EQ(platf::vgamepad::select_profile("ds5", dualshock, true, true, all_profiles)->profile, lvg::profile::dualsense);

  // A matched model the driver lacks falls back to its closest sibling.
  const auto dualsense_only = lvg::profile_bit(lvg::profile::dualsense);
  EXPECT_EQ(platf::vgamepad::select_profile("auto", dualshock, true, true, dualsense_only)->profile, lvg::profile::dualsense);
}

TEST(VgamepadProfileTest, AutoSelectsDualSenseForUnknownControllersWithSensors) {
  EXPECT_EQ(auto_profile(LI_CTYPE_UNKNOWN, LI_CCAP_GYRO), lvg::profile::dualsense);
  EXPECT_EQ(auto_profile(LI_CTYPE_UNKNOWN, LI_CCAP_TOUCHPAD), lvg::profile::dualsense);

  const platf::gamepad_arrival_t metadata {LI_CTYPE_UNKNOWN, LI_CCAP_GYRO | LI_CCAP_TOUCHPAD, 0};
  EXPECT_EQ(platf::vgamepad::select_profile("auto", metadata, false, false, all_profiles)->profile, lvg::profile::xbox_series);
}

TEST(VgamepadProfileTest, ManualSelectionWinsOverClientType) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_PS, 0, 0};
  EXPECT_EQ(platf::vgamepad::select_profile("ds4", metadata, true, true, all_profiles)->profile, lvg::profile::dualshock_4);
  EXPECT_EQ(platf::vgamepad::select_profile("x360", metadata, true, true, all_profiles)->profile, lvg::profile::xbox_series);
}

TEST(VgamepadProfileTest, FallsBackToTheClosestProfileTheDriverOffers) {
  const auto playstation = lvg::profile_bit(lvg::profile::dualshock_4) | lvg::profile_bit(lvg::profile::xbox_one);
  EXPECT_EQ(auto_profile(LI_CTYPE_PS, 0, playstation), lvg::profile::dualshock_4);
  EXPECT_EQ(auto_profile(LI_CTYPE_XBOX, 0, playstation), lvg::profile::xbox_one);

  const auto xbox_only = lvg::profile_bit(lvg::profile::xbox_series);
  EXPECT_EQ(auto_profile(LI_CTYPE_PS, 0, xbox_only), lvg::profile::xbox_series);
  EXPECT_EQ(auto_profile(LI_CTYPE_STEAM, 0, xbox_only), lvg::profile::xbox_series);

  const auto switch_only = lvg::profile_bit(lvg::profile::switch_pro);
  EXPECT_EQ(auto_profile(LI_CTYPE_XBOX, 0, switch_only), lvg::profile::switch_pro);
}

TEST(VgamepadProfileTest, ReportsNoProfileWhenTheDriverOffersNone) {
  const platf::gamepad_arrival_t metadata {LI_CTYPE_PS, 0, 0};
  EXPECT_FALSE(platf::vgamepad::select_profile("auto", metadata, true, true, 0).has_value());
}

TEST(VgamepadProfileTest, KnowsWhichConfiguredProfilesUseControllerExtensions) {
  using platf::vgamepad::configured_gamepad_has_controller_extensions;
  EXPECT_TRUE(configured_gamepad_has_controller_extensions("auto"));
  EXPECT_TRUE(configured_gamepad_has_controller_extensions("ds5"));
  EXPECT_TRUE(configured_gamepad_has_controller_extensions("ds4"));
  EXPECT_TRUE(configured_gamepad_has_controller_extensions("switch"));  // motion without a touchpad
  EXPECT_FALSE(configured_gamepad_has_controller_extensions("xseries"));
  EXPECT_FALSE(configured_gamepad_has_controller_extensions("x360"));
  EXPECT_FALSE(configured_gamepad_has_controller_extensions("generic"));
}

TEST(VgamepadProfileTest, ListsGamepadChoicesByDriverAvailability) {
  using platf::vgamepad::supported_gamepads;
  const auto all = supported_gamepads(std::nullopt);
  ASSERT_EQ(all.size(), 7u);
  EXPECT_EQ(all[0].name, "auto");
  EXPECT_TRUE(std::ranges::all_of(all, [](const auto &gamepad) {
    return gamepad.is_enabled;
  }));

  const auto missing = supported_gamepads(0);
  EXPECT_TRUE(std::ranges::none_of(missing, [](const auto &gamepad) {
    return gamepad.is_enabled;
  }));
  EXPECT_EQ(missing[1].reason_disabled, "gamepads.vgamepad-not-available");

  const auto partial = supported_gamepads(lvg::profile_bit(lvg::profile::dualsense));
  for (const auto &gamepad : partial) {
    EXPECT_EQ(gamepad.is_enabled, gamepad.name == "auto" || gamepad.name == "ds5") << gamepad.name;
  }
}

TEST(VgamepadProfileTest, ReportsMotionAndTouchpadSupport) {
  using namespace platf::vgamepad;
  EXPECT_TRUE(profile_has_motion(lvg::profile::dualsense));
  EXPECT_TRUE(profile_has_motion(lvg::profile::switch_pro));
  EXPECT_TRUE(profile_has_motion(lvg::profile::steam_controller));
  EXPECT_FALSE(profile_has_motion(lvg::profile::xbox_series));
  EXPECT_TRUE(profile_has_touchpad(lvg::profile::dualshock_4));
  EXPECT_FALSE(profile_has_touchpad(lvg::profile::switch_pro));
  EXPECT_FALSE(profile_has_touchpad(lvg::profile::xbox_one));
}

TEST(VgamepadInputTest, CopiesAxesAndKeepsOnlyDriverButtons) {
  const platf::gamepad_state_t state {
    platf::A | platf::DPAD_UP | platf::TOUCHPAD_BUTTON | platf::MISC_BUTTON | 0x0800u | 0x40000000u,
    12,
    250,
    -32768,
    32767,
    100,
    -100,
  };
  const auto request = platf::vgamepad::make_input_state(3, state, lvg::profile::xbox_series, false);
  EXPECT_EQ(request.header.size, sizeof(request));
  EXPECT_EQ(request.header.version, lvg::k_protocol_version);
  EXPECT_EQ(request.controller_id, 3u);
  EXPECT_EQ(request.buttons, platf::A | platf::DPAD_UP | platf::TOUCHPAD_BUTTON | platf::MISC_BUTTON);
  EXPECT_EQ(request.left_trigger, 12);
  EXPECT_EQ(request.right_trigger, 250);
  EXPECT_EQ(request.left_x, -32768);
  EXPECT_EQ(request.left_y, 32767);
  EXPECT_EQ(request.right_x, 100);
  EXPECT_EQ(request.right_y, -100);
}

TEST(VgamepadInputTest, PressesTheTouchpadWithBackOnlyWhenConfiguredForTouchpadProfiles) {
  const platf::gamepad_state_t back {platf::BACK, 0, 0, 0, 0, 0, 0};
  using platf::vgamepad::make_input_state;
  EXPECT_EQ(make_input_state(0, back, lvg::profile::dualsense, true).buttons, platf::BACK | platf::TOUCHPAD_BUTTON);
  EXPECT_EQ(make_input_state(0, back, lvg::profile::dualsense, false).buttons, platf::BACK);
  EXPECT_EQ(make_input_state(0, back, lvg::profile::xbox_series, true).buttons, platf::BACK);
}

TEST(VgamepadInputTest, KeepsHeldSticksAndTriggersStreaming) {
  using platf::vgamepad::input_needs_keepalive;
  using platf::vgamepad::make_input_state;
  const platf::gamepad_state_t neutral {platf::A, 0, 0, 0, 0, 0, 0};
  const platf::gamepad_state_t right_stick {0, 0, 0, 0, 0, 12000, 0};
  const platf::gamepad_state_t trigger {0, 0, 40, 0, 0, 0, 0};
  EXPECT_FALSE(input_needs_keepalive(make_input_state(0, neutral, lvg::profile::xbox_series, false), lvg::profile::xbox_series));
  EXPECT_TRUE(input_needs_keepalive(make_input_state(0, right_stick, lvg::profile::xbox_series, false), lvg::profile::xbox_series));
  EXPECT_TRUE(input_needs_keepalive(make_input_state(0, trigger, lvg::profile::dualsense, false), lvg::profile::dualsense));
  EXPECT_FALSE(input_needs_keepalive(make_input_state(0, right_stick, lvg::profile::steam_controller, false), lvg::profile::steam_controller));
}

TEST(VgamepadInputTest, TranslatesTouchEvents) {
  using platf::vgamepad::to_touch_event;
  EXPECT_EQ(to_touch_event(LI_TOUCH_EVENT_DOWN), lvg::touch_event::down);
  EXPECT_EQ(to_touch_event(LI_TOUCH_EVENT_UP), lvg::touch_event::up);
  EXPECT_EQ(to_touch_event(LI_TOUCH_EVENT_MOVE), lvg::touch_event::move);
  EXPECT_EQ(to_touch_event(LI_TOUCH_EVENT_CANCEL), lvg::touch_event::cancel);
  EXPECT_EQ(to_touch_event(LI_TOUCH_EVENT_CANCEL_ALL), lvg::touch_event::cancel_all);
  EXPECT_FALSE(to_touch_event(LI_TOUCH_EVENT_HOVER).has_value());
  EXPECT_FALSE(to_touch_event(LI_TOUCH_EVENT_BUTTON_ONLY).has_value());
  EXPECT_FALSE(to_touch_event(LI_TOUCH_EVENT_HOVER_LEAVE).has_value());
}

TEST(VgamepadInputTest, TranslatesBatteryStatesWhoseValuesDiffer) {
  using platf::vgamepad::to_battery_state;
  EXPECT_EQ(to_battery_state(LI_BATTERY_STATE_FULL), lvg::battery_state::full);
  EXPECT_EQ(to_battery_state(LI_BATTERY_STATE_NOT_CHARGING), lvg::battery_state::not_charging);
  EXPECT_EQ(to_battery_state(LI_BATTERY_STATE_CHARGING), lvg::battery_state::charging);
  EXPECT_EQ(to_battery_state(LI_BATTERY_STATE_DISCHARGING), lvg::battery_state::discharging);
  EXPECT_EQ(to_battery_state(LI_BATTERY_STATE_NOT_PRESENT), lvg::battery_state::not_present);
  EXPECT_EQ(to_battery_state(0xEE), lvg::battery_state::unknown);
}

TEST(VgamepadInputTest, ScalesMotionToSaturatedMilliUnits) {
  using platf::vgamepad::to_milli_units;
  EXPECT_EQ(to_milli_units(9.81f), 9810);
  EXPECT_EQ(to_milli_units(-250.5f), -250500);
  EXPECT_EQ(to_milli_units(std::numeric_limits<float>::quiet_NaN()), 0);
  EXPECT_EQ(to_milli_units(1e12f), 2147483000);
  EXPECT_EQ(to_milli_units(-1e12f), -2147483000);
}

TEST(VgamepadInputTest, NormalizesTouchCoordinates) {
  using platf::vgamepad::to_normalized_touch;
  EXPECT_EQ(to_normalized_touch(0.0f), 0);
  EXPECT_EQ(to_normalized_touch(-0.5f), 0);
  EXPECT_EQ(to_normalized_touch(1.0f), 65535);
  EXPECT_EQ(to_normalized_touch(2.0f), 65535);
  EXPECT_EQ(to_normalized_touch(0.5f), 32767);
  EXPECT_EQ(to_normalized_touch(std::numeric_limits<float>::quiet_NaN()), 0);
}

TEST(VgamepadFeedbackTest, ForwardsPlayStationRumbleLightbarAndTriggerEffects) {
  lvg::playstation_output_feedback payload {};
  payload.low_frequency = 0x1234;
  payload.high_frequency = 0x5678;
  payload.red = 1;
  payload.green = 2;
  payload.blue = 3;
  payload.valid = lvg::ps_output_lightbar_valid | lvg::ps_output_triggers_valid;
  payload.left_trigger.mode = 0x21;
  payload.left_trigger.parameters[0] = 7;
  payload.right_trigger.mode = 0x26;
  payload.right_trigger.parameters[9] = 9;

  platf::vgamepad::feedback_state_t state;
  const auto messages = platf::vgamepad::decode_feedback(make_event(lvg::feedback_type::playstation_output, payload), 2, state);
  ASSERT_EQ(messages.size(), 3u);

  EXPECT_EQ(messages[0].type, platf::gamepad_feedback_e::rumble);
  EXPECT_EQ(messages[0].id, 2);
  EXPECT_EQ(messages[0].data.rumble.lowfreq, 0x1234);
  EXPECT_EQ(messages[0].data.rumble.highfreq, 0x5678);

  EXPECT_EQ(messages[1].type, platf::gamepad_feedback_e::set_rgb_led);
  EXPECT_EQ(messages[1].data.rgb_led.r, 1);
  EXPECT_EQ(messages[1].data.rgb_led.g, 2);
  EXPECT_EQ(messages[1].data.rgb_led.b, 3);

  EXPECT_EQ(messages[2].type, platf::gamepad_feedback_e::set_adaptive_triggers);
  EXPECT_EQ(messages[2].data.adaptive_triggers.event_flags, DS_EFFECT_LEFT_TRIGGER | DS_EFFECT_RIGHT_TRIGGER);
  EXPECT_EQ(messages[2].data.adaptive_triggers.type_left, 0x21);
  EXPECT_EQ(messages[2].data.adaptive_triggers.type_right, 0x26);
  EXPECT_EQ(messages[2].data.adaptive_triggers.left[0], 7);
  EXPECT_EQ(messages[2].data.adaptive_triggers.right[9], 9);
}

TEST(VgamepadFeedbackTest, DropsUnchangedRepeats) {
  lvg::playstation_output_feedback payload {};
  payload.low_frequency = 100;
  payload.valid = lvg::ps_output_lightbar_valid | lvg::ps_output_player_leds_valid;
  payload.player_leds = 0x04;

  platf::vgamepad::feedback_state_t state;
  const auto event = make_event(lvg::feedback_type::playstation_output, payload);
  EXPECT_EQ(platf::vgamepad::decode_feedback(event, 0, state).size(), 3u);
  EXPECT_TRUE(platf::vgamepad::decode_feedback(event, 0, state).empty());

  payload.low_frequency = 0;
  const auto stop = platf::vgamepad::decode_feedback(make_event(lvg::feedback_type::playstation_output, payload), 0, state);
  ASSERT_EQ(stop.size(), 1u);
  EXPECT_EQ(stop[0].type, platf::gamepad_feedback_e::rumble);
  EXPECT_EQ(stop[0].data.rumble.lowfreq, 0);
}

TEST(VgamepadFeedbackTest, ForwardsXboxTriggerRumble) {
  lvg::xbox_rumble_feedback payload {};
  payload.low_frequency = 10;
  payload.high_frequency = 20;
  payload.left_trigger = 30;
  payload.right_trigger = 40;

  platf::vgamepad::feedback_state_t state;
  const auto messages = platf::vgamepad::decode_feedback(make_event(lvg::feedback_type::xbox_rumble, payload), 1, state);
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_EQ(messages[0].type, platf::gamepad_feedback_e::rumble);
  EXPECT_EQ(messages[1].type, platf::gamepad_feedback_e::rumble_triggers);
  EXPECT_EQ(messages[1].data.rumble_triggers.left_trigger, 30);
  EXPECT_EQ(messages[1].data.rumble_triggers.right_trigger, 40);
}

TEST(VgamepadFeedbackTest, IgnoresMalformedAndUnknownEvents) {
  lvg::xbox_rumble_feedback payload {};
  payload.low_frequency = 10;
  auto event = make_event(lvg::feedback_type::xbox_rumble, payload);
  event.payload_size = 3;

  platf::vgamepad::feedback_state_t state;
  EXPECT_TRUE(platf::vgamepad::decode_feedback(event, 0, state).empty());

  event = make_event(lvg::feedback_type::steam_haptic, lvg::steam_haptic_feedback {});
  EXPECT_TRUE(platf::vgamepad::decode_feedback(event, 0, state).empty());
}
#endif
