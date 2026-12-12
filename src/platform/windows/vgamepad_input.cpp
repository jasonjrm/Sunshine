/**
 * @file src/platform/windows/vgamepad_input.cpp
 * @brief Definitions for the libvirtualgamepad (VHF) Windows gamepad backend.
 */
// platform includes
#include <Windows.h>

// standard includes
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <tuple>

// lib includes
#include <libvirtualgamepad/client.h>

// local includes
#include "src/config.h"
#include "src/logging.h"
#include "src/utility.h"
#include "vgamepad_input.h"

using namespace std::literals;

namespace platf::vgamepad {
  namespace {
    /**
     * @brief Moonlight button bits the driver understands.
     *
     * D-pad through Home, the four face buttons, the paddles, the touchpad click
     * and the misc button. The driver's Steam Controller metadata bits are not
     * client-settable.
     */
    constexpr std::uint32_t supported_button_mask = 0x0007FFu | 0x00F000u | 0x0F0000u | 0x100000u | 0x200000u;

    /**
     * @brief Sunshine profile names offered by this backend, in web UI order.
     */
    constexpr std::array profile_names {"x360"sv, "xone"sv, "xseries"sv, "ds4"sv, "ds5"sv, "switch"sv};

    /**
     * @brief How many feedback events to drain per slot on each poll.
     */
    constexpr int feedback_drain_per_poll = 8;

    /**
     * @brief Interval between feedback polls.
     */
    constexpr auto poll_interval = 4ms;

    /**
     * @brief Resend an unchanged, non-neutral input report after this long (a real pad streams at 125+ Hz).
     */
    constexpr auto keepalive_interval = 8ms;

    /**
     * @brief Polls (about 5 s) of fast retries for a controller the driver removed.
     */
    constexpr int fast_recreate_attempts = 1250;

    /**
     * @brief After the fast retries, retry a removed controller once per this many polls (about 1 s).
     */
    constexpr int slow_recreate_interval = 250;

    /**
     * @brief Minimum time between attempts to reopen the driver after its control device went away.
     */
    constexpr auto reconnect_interval = 1s;

    /**
     * @brief Backend contexts alive in this process. A context holds the control device, which is opened
     *        exclusively, so while one exists a second probe would fail with a sharing violation. Counting
     *        contexts rather than open handles keeps the count up while a context reconnects.
     */
    std::atomic<int> live_contexts {0};

    /**
     * @brief Live contexts whose driver connection is open. A context keeps counting while it reconnects
     *        and stops counting only once reopening the driver fails.
     */
    std::atomic<int> connected_contexts {0};

    /**
     * @brief Check whether a driver status means the control device itself is gone or stopped.
     *
     * ERROR_DEVICE_REMOVED and ERROR_NOT_FOUND are per controller (sleep, PnP removal) and are recovered by
     * creating the controller again on the same handle.
     *
     * @param status Win32 status from the driver.
     * @return True when only a new connection can recover.
     */
    bool is_dead_handle(const DWORD status) {
      // ERROR_NOT_READY is deliberately absent: the driver also returns it for one controller (inactive or
      // stopping slot, device powered off around sleep), and reconnecting would drop every other pad.
      return status == ERROR_INVALID_HANDLE || status == ERROR_NO_SUCH_DEVICE || status == ERROR_DEV_NOT_EXIST ||
             status == ERROR_BAD_COMMAND;
    }

    /**
     * @brief Check whether the driver can create a profile.
     *
     * @param available Profile mask reported by the driver.
     * @param profile Profile to check.
     * @return True when the profile's bit is set.
     */
    bool is_available(const lvg::profile_mask_t available, const lvg::profile profile) {
      return (available & lvg::profile_bit(profile)) != 0;
    }

    /**
     * @brief Human-readable profile name for logs.
     *
     * @param profile Driver profile.
     * @return Display name.
     */
    std::string_view display_name(const lvg::profile profile) {
      using enum lvg::profile;
      switch (profile) {
        case xbox_one:
          return "Xbox One controller"sv;
        case xbox_series:
          return "Xbox Series controller"sv;
        case dualshock_4:
          return "DualShock 4 controller"sv;
        case dualsense:
          return "DualSense controller"sv;
        case switch_pro:
          return "Nintendo Switch Pro controller"sv;
        case steam_controller:
          return "Steam Controller"sv;
        default:
          return "controller"sv;
      }
    }

    /**
     * @brief Initialize a protocol request header.
     *
     * @tparam T Request type.
     * @return Request with its header filled and every other field zero.
     */
    template<typename T>
    T make_request() {
      T request {};
      request.header.size = sizeof(T);
      request.header.version = lvg::k_protocol_version;
      return request;
    }

    /**
     * @brief Copy a fixed-size protocol payload out of a feedback event.
     *
     * @tparam T Payload type.
     * @param event Feedback event.
     * @param payload Destination.
     * @return False when the event's payload size does not match `T`.
     */
    template<typename T>
    bool read_payload(const lvg::feedback_event &event, T &payload) {
      if (event.payload_size != sizeof(T) || sizeof(T) > sizeof(event.payload)) {
        return false;
      }
      std::memcpy(&payload, event.payload, sizeof(T));
      return true;
    }

    /**
     * @brief Queue a rumble message when the motor levels changed.
     *
     * @param messages Output messages.
     * @param client_index Client-relative controller index.
     * @param state Last forwarded values.
     * @param low Low-frequency motor.
     * @param high High-frequency motor.
     */
    void add_rumble(std::vector<gamepad_feedback_msg_t> &messages, const std::uint16_t client_index, feedback_state_t &state, const std::uint16_t low, const std::uint16_t high) {
      const auto rumble = std::pair {low, high};
      if (state.rumble != rumble) {
        state.rumble = rumble;
        messages.push_back(gamepad_feedback_msg_t::make_rumble(client_index, low, high));
      }
    }

    /**
     * @brief Queue an RGB LED message when the colour changed.
     *
     * @param messages Output messages.
     * @param client_index Client-relative controller index.
     * @param state Last forwarded values.
     * @param rgb New colour.
     */
    void add_rgb(std::vector<gamepad_feedback_msg_t> &messages, const std::uint16_t client_index, feedback_state_t &state, const std::array<std::uint8_t, 3> &rgb) {
      if (state.rgb != rgb) {
        state.rgb = rgb;
        messages.push_back(gamepad_feedback_msg_t::make_rgb_led(client_index, rgb[0], rgb[1], rgb[2]));
      }
    }
  }  // namespace

  std::optional<lvg::profile> profile_for_name(const std::string_view name) {
    if (name == "x360"sv || name == "xseries"sv) {
      return lvg::profile::xbox_series;
    }
    if (name == "xone"sv) {
      return lvg::profile::xbox_one;
    }
    if (name == "ds4"sv) {
      return lvg::profile::dualshock_4;
    }
    if (name == "ds5"sv) {
      return lvg::profile::dualsense;
    }
    if (name == "switch"sv) {
      return lvg::profile::switch_pro;
    }
    return std::nullopt;
  }

  std::optional<lvg::profile> profile_for_model(const gamepad_arrival_t &metadata) {
    switch (metadata.model) {
      case gamepad_model_t::xbox_360:
      case gamepad_model_t::xbox_series:
        return metadata.type == LI_CTYPE_XBOX ? std::optional {lvg::profile::xbox_series} : std::nullopt;
      case gamepad_model_t::xbox_one:
        return metadata.type == LI_CTYPE_XBOX ? std::optional {lvg::profile::xbox_one} : std::nullopt;
      case gamepad_model_t::dualshock4:
        return metadata.type == LI_CTYPE_PS ? std::optional {lvg::profile::dualshock_4} : std::nullopt;
      case gamepad_model_t::dualsense:
        return metadata.type == LI_CTYPE_PS ? std::optional {lvg::profile::dualsense} : std::nullopt;
      case gamepad_model_t::switch_pro:
        return metadata.type == LI_CTYPE_NINTENDO ? std::optional {lvg::profile::switch_pro} : std::nullopt;
      default:
        return std::nullopt;
    }
  }

  std::optional<profile_choice_t> select_profile(const std::string_view configured, const gamepad_arrival_t &metadata, const bool motion_as_ds4, const bool touchpad_as_ds4, const lvg::profile_mask_t available) {
    profile_choice_t choice {lvg::profile::xbox_series, "default"sv};

    if (configured != "auto"sv) {
      if (const auto profile = profile_for_name(configured)) {
        choice = {*profile, configured == "x360"sv ? "manual selection; Xbox 360 is emulated as Xbox Series"sv : "manual selection"sv};
      } else {
        choice = {lvg::profile::xbox_series, "configured profile is not supported by the driver"sv};
      }
    } else if (const auto model = profile_for_model(metadata)) {
      choice = {*model, "auto-selected by client-reported model"sv};
    } else if (metadata.type == LI_CTYPE_PS) {
      choice = {lvg::profile::dualsense, "auto-selected by client-reported type"sv};
    } else if (metadata.type == LI_CTYPE_NINTENDO) {
      choice = {lvg::profile::switch_pro, "auto-selected by client-reported type"sv};
    } else if (metadata.type == LI_CTYPE_STEAM) {
      choice = {lvg::profile::steam_controller, "auto-selected by client-reported type"sv};
    } else if (metadata.type == LI_CTYPE_XBOX) {
      choice = {lvg::profile::xbox_series, "auto-selected by client-reported type"sv};
    } else if (motion_as_ds4 && (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO))) {
      choice = {lvg::profile::dualsense, "auto-selected by motion sensor presence"sv};
    } else if (touchpad_as_ds4 && (metadata.capabilities & LI_CCAP_TOUCHPAD)) {
      choice = {lvg::profile::dualsense, "auto-selected by touchpad presence"sv};
    }

    if (is_available(available, choice.profile)) {
      return choice;
    }

    // The closest sibling keeps the most features: touchpad and motion for PlayStation, XInput for Xbox.
    std::optional<lvg::profile> sibling;
    switch (choice.profile) {
      case lvg::profile::dualsense:
        sibling = lvg::profile::dualshock_4;
        break;
      case lvg::profile::dualshock_4:
      case lvg::profile::steam_controller:
        sibling = lvg::profile::dualsense;
        break;
      case lvg::profile::xbox_series:
        sibling = lvg::profile::xbox_one;
        break;
      case lvg::profile::xbox_one:
        sibling = lvg::profile::xbox_series;
        break;
      default:
        break;
    }
    if (sibling && is_available(available, *sibling)) {
      return profile_choice_t {*sibling, "closest profile the installed driver offers"sv};
    }
    for (const auto fallback : {lvg::profile::xbox_series, lvg::profile::xbox_one, lvg::profile::dualsense, lvg::profile::dualshock_4, lvg::profile::switch_pro, lvg::profile::steam_controller}) {
      if (is_available(available, fallback)) {
        return profile_choice_t {fallback, "the selected profile is unavailable in the installed driver"sv};
      }
    }
    return std::nullopt;
  }

  bool profile_has_motion(const lvg::profile profile) {
    return profile == lvg::profile::dualshock_4 || profile == lvg::profile::dualsense ||
           profile == lvg::profile::switch_pro || profile == lvg::profile::steam_controller;
  }

  bool profile_has_touchpad(const lvg::profile profile) {
    return profile == lvg::profile::dualshock_4 || profile == lvg::profile::dualsense ||
           profile == lvg::profile::steam_controller;
  }

  lvg::input_state_request make_input_state(const std::uint32_t controller_id, const gamepad_state_t &state, const lvg::profile profile, const bool back_as_touchpad_click) {
    auto request = make_request<lvg::input_state_request>();
    request.controller_id = controller_id;
    request.buttons = state.buttonFlags & supported_button_mask;
    if (back_as_touchpad_click && profile_has_touchpad(profile) && (state.buttonFlags & BACK)) {
      request.buttons |= TOUCHPAD_BUTTON;
    }
    request.left_x = state.lsX;
    request.left_y = state.lsY;
    request.right_x = state.rsX;
    request.right_y = state.rsY;
    request.left_trigger = state.lt;
    request.right_trigger = state.rt;
    return request;
  }

  bool input_needs_keepalive(const lvg::input_state_request &input, const lvg::profile profile) {
    if (profile == lvg::profile::steam_controller) {
      return false;
    }
    return input.left_x != 0 || input.left_y != 0 || input.right_x != 0 || input.right_y != 0 ||
           input.left_trigger != 0 || input.right_trigger != 0;
  }

  std::optional<lvg::touch_event> to_touch_event(const std::uint8_t li_event) {
    switch (li_event) {
      case LI_TOUCH_EVENT_DOWN:
        return lvg::touch_event::down;
      case LI_TOUCH_EVENT_UP:
        return lvg::touch_event::up;
      case LI_TOUCH_EVENT_MOVE:
        return lvg::touch_event::move;
      case LI_TOUCH_EVENT_CANCEL:
        return lvg::touch_event::cancel;
      case LI_TOUCH_EVENT_CANCEL_ALL:
        return lvg::touch_event::cancel_all;
      default:
        // Hover, hover-leave and button-only have no touchpad equivalent; the
        // touchpad click itself arrives in the button flags.
        return std::nullopt;
    }
  }

  lvg::battery_state to_battery_state(const std::uint8_t li_state) {
    switch (li_state) {
      case LI_BATTERY_STATE_NOT_PRESENT:
        return lvg::battery_state::not_present;
      case LI_BATTERY_STATE_DISCHARGING:
        return lvg::battery_state::discharging;
      case LI_BATTERY_STATE_CHARGING:
        return lvg::battery_state::charging;
      case LI_BATTERY_STATE_NOT_CHARGING:
        return lvg::battery_state::not_charging;
      case LI_BATTERY_STATE_FULL:
        return lvg::battery_state::full;
      default:
        return lvg::battery_state::unknown;
    }
  }

  std::int32_t to_milli_units(const float value) {
    if (std::isnan(value)) {
      return 0;
    }
    const auto scaled = static_cast<double>(value) * 1000.0;
    constexpr double limit = 2147483000.0;
    return static_cast<std::int32_t>(std::clamp(scaled, -limit, limit));
  }

  std::uint16_t to_normalized_touch(const float value) {
    if (!(value > 0.0f)) {  // Also catches NaN.
      return 0;
    }
    if (value >= 1.0f) {
      return 65535;
    }
    return static_cast<std::uint16_t>(value * 65535.0f);
  }

  std::vector<gamepad_feedback_msg_t> decode_feedback(const lvg::feedback_event &event, const std::uint16_t client_index, feedback_state_t &state) {
    std::vector<gamepad_feedback_msg_t> messages;

    switch (event.type) {
      case lvg::feedback_type::playstation_output:
        {
          lvg::playstation_output_feedback payload {};
          if (!read_payload(event, payload)) {
            break;
          }
          add_rumble(messages, client_index, state, payload.low_frequency, payload.high_frequency);
          if (payload.valid & lvg::ps_output_lightbar_valid) {
            add_rgb(messages, client_index, state, {payload.red, payload.green, payload.blue});
          }
          if ((payload.valid & lvg::ps_output_player_leds_valid) && state.player_leds != payload.player_leds) {
            state.player_leds = payload.player_leds;
            messages.push_back(gamepad_feedback_msg_t::make_player_leds(client_index, payload.player_leds, 0));
          }
          if (payload.valid & lvg::ps_output_triggers_valid) {
            std::array<std::uint8_t, 22> programs {};
            programs[0] = payload.left_trigger.mode;
            std::memcpy(&programs[1], payload.left_trigger.parameters, 10);
            programs[11] = payload.right_trigger.mode;
            std::memcpy(&programs[12], payload.right_trigger.parameters, 10);
            if (state.trigger_effects != programs) {
              state.trigger_effects = programs;
              std::array<std::uint8_t, 10> left {};
              std::array<std::uint8_t, 10> right {};
              std::memcpy(left.data(), payload.left_trigger.parameters, left.size());
              std::memcpy(right.data(), payload.right_trigger.parameters, right.size());
              // Both triggers travel in one output report, so both are always current.
              messages.push_back(gamepad_feedback_msg_t::make_adaptive_triggers(client_index, DS_EFFECT_LEFT_TRIGGER | DS_EFFECT_RIGHT_TRIGGER, payload.left_trigger.mode, payload.right_trigger.mode, left, right));
            }
          }
          break;
        }
      case lvg::feedback_type::xbox_rumble:
        {
          lvg::xbox_rumble_feedback payload {};
          if (!read_payload(event, payload)) {
            break;
          }
          add_rumble(messages, client_index, state, payload.low_frequency, payload.high_frequency);
          const auto triggers = std::pair {payload.left_trigger, payload.right_trigger};
          if (state.trigger_rumble != triggers) {
            state.trigger_rumble = triggers;
            messages.push_back(gamepad_feedback_msg_t::make_rumble_triggers(client_index, payload.left_trigger, payload.right_trigger));
          }
          break;
        }
      case lvg::feedback_type::generic_rumble_rgb:
      case lvg::feedback_type::generic_rumble:
        {
          lvg::generic_rumble_rgb_feedback payload {};
          if (!read_payload(event, payload)) {
            break;
          }
          add_rumble(messages, client_index, state, payload.low_frequency, payload.high_frequency);
          if (event.type == lvg::feedback_type::generic_rumble_rgb) {
            add_rgb(messages, client_index, state, {payload.red, payload.green, payload.blue});
          }
          break;
        }
      default:
        // Steam Controller haptics and settings have no client message in this protocol yet.
        break;
    }

    return messages;
  }

  namespace {
    /**
     * @brief The installed driver, through `lvg::client`.
     */
    class lvg_driver_t final: public driver_t {
    public:
      DWORD connect() override {
        return client.connect();
      }

      lvg::profile_mask_t available_profiles() const override {
        return client.available_profiles();
      }

      std::uint32_t maximum_controllers() const override {
        return client.maximum_controllers();
      }

      DWORD create_controller(const std::uint32_t controller_id, const lvg::profile profile) override {
        return client.create_controller(controller_id, profile);
      }

      DWORD destroy_controller(const std::uint32_t controller_id) override {
        return client.destroy_controller(controller_id);
      }

      DWORD submit_input_state(const lvg::input_state_request &input) override {
        return client.submit_input_state(input);
      }

      DWORD submit_touch_state(const lvg::touch_state_request &input) override {
        return client.submit_touch_state(input);
      }

      DWORD submit_motion_state(const lvg::motion_state_request &input) override {
        return client.submit_motion_state(input);
      }

      DWORD submit_battery_state(const lvg::battery_state_request &input) override {
        return client.submit_battery_state(input);
      }

      DWORD poll_feedback(const std::uint32_t controller_id, lvg::feedback_event *event) override {
        return client.poll_feedback(controller_id, event);
      }

    private:
      lvg::client client;  ///< Driver control handle; closing it releases every controller it created.
    };

    /**
     * @brief Test override for the driver factory; empty in production.
     *
     * @return The factory slot.
     */
    driver_factory_t &driver_factory_override() {
      static driver_factory_t factory;
      return factory;
    }

    /**
     * @brief Make the driver: the test override when set, otherwise the installed driver.
     *
     * @return Unconnected driver.
     */
    std::unique_ptr<driver_t> make_driver() {
      if (const auto &factory = driver_factory_override()) {
        return factory();
      }
      return std::make_unique<lvg_driver_t>();
    }
  }  // namespace

  void testing::set_driver_factory(driver_factory_t factory) {
    driver_factory_override() = std::move(factory);
  }

  bool configured_gamepad_has_controller_extensions(const std::string_view configured) {
    if (configured == "auto"sv) {
      return true;
    }
    const auto profile = profile_for_name(configured);
    return profile && (profile_has_touchpad(*profile) || profile_has_motion(*profile));
  }

  std::vector<supported_gamepad_t> supported_gamepads(const std::optional<lvg::profile_mask_t> available) {
    std::vector<supported_gamepad_t> gamepads;
    gamepads.emplace_back("auto", !available || *available != 0, available && *available == 0 ? "gamepads.vgamepad-not-available" : "");
    for (const auto name : profile_names) {
      const auto profile = profile_for_name(name);
      if (!available) {
        gamepads.emplace_back(std::string {name}, true, "");
      } else if (*available == 0) {
        gamepads.emplace_back(std::string {name}, false, "gamepads.vgamepad-not-available");
      } else {
        const auto enabled = profile && is_available(*available, *profile);
        gamepads.emplace_back(std::string {name}, enabled, enabled ? "" : "gamepads.vgamepad-profile-unavailable");
      }
    }
    return gamepads;
  }

  bool driver_available() {
    if (live_contexts.load(std::memory_order_acquire) > 0) {
      // A context holds the exclusive device; it knows whether the driver is reachable.
      return connected_contexts.load(std::memory_order_acquire) > 0;
    }
    return make_driver()->connect() == ERROR_SUCCESS;
  }

  /**
   * @brief One driver controller slot.
   */
  struct slot_t {
    bool active = false;  ///< Whether a controller exists in this slot.
    bool needs_recreate = false;  ///< The driver removed the controller (sleep, PnP) and it must be created again.
    int recreate_polls = 0;  ///< Polls since the controller was removed; paces retries (fast, then once a second).
    bool warned_submit = false;  ///< A submit failure was already logged.
    lvg::profile profile {};  ///< Driver profile of the controller.
    std::uint8_t client_relative_index = 0;  ///< Index used for feedback to the client.
    bool wants_motion = false;  ///< Ask the client for motion samples after (re)creation.
    feedback_queue_t feedback_queue;  ///< Feedback destination.
    feedback_state_t feedback;  ///< Last forwarded feedback.
    std::map<std::uint32_t, std::uint8_t> contact_of_pointer;  ///< Client pointer to touch contact.
    std::uint8_t free_contacts = 0x3;  ///< Bitmask of free touch contacts 0 and 1.
    std::array<std::uint8_t, 2> pointers_on_contact {};  ///< Steam Controller: client pointers holding each pad down.
    std::array<std::uint32_t, 2> contact_owner {};  ///< Steam Controller: the pointer whose moves drive each pad.
    std::optional<lvg::input_state_request> last_input;  ///< Replayed after recreation and resent while held.
    std::chrono::steady_clock::time_point last_input_sent {};  ///< When the input report last went to the driver.
    std::optional<lvg::battery_state_request> last_battery;  ///< Replayed after recreation.

    /**
     * @brief Forget every touch contact, as after recreation or a client cancel-all.
     */
    void reset_touch() {
      contact_of_pointer.clear();
      free_contacts = 0x3;
      pointers_on_contact = {};
      contact_owner = {};
    }

    /**
     * @brief Ask the client to start sending accelerometer and gyroscope samples.
     */
    void request_motion() const {
      if (wants_motion && feedback_queue) {
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(client_relative_index, LI_MOTION_TYPE_ACCEL, 100));
        feedback_queue->raise(gamepad_feedback_msg_t::make_motion_event_state(client_relative_index, LI_MOTION_TYPE_GYRO, 100));
      }
    }
  };

  /**
   * @brief Driver connection, slots and the feedback thread.
   */
  struct context_t::impl_t {
    std::unique_ptr<driver_t> driver;  ///< Driver connection; owns every slot it created.
    mutable std::mutex mutex;  ///< Serialises every client call (the client is not thread-safe).
    std::array<slot_t, MAX_GAMEPADS> slots;  ///< Controller slots by global gamepad index.
    int active_count = 0;  ///< Active slots; the worker sleeps while it is zero.
    lvg::profile_mask_t available_profiles = 0;  ///< Read at connect and reconnect; guarded by the mutex.
    std::uint32_t maximum_controllers = 0;  ///< Read at connect and reconnect; guarded by the mutex.
    std::condition_variable wake;  ///< Wakes the worker when a slot becomes active or on shutdown.
    std::chrono::steady_clock::time_point last_reconnect {};  ///< Last attempt to reopen the driver.

    bool connected = false;  ///< Whether this context's driver connection is open (counted in connected_contexts).

    /**
     * @brief Record whether the driver connection is open, keeping connected_contexts in step.
     *
     * @param now_connected New connection state.
     */
    void set_connected(const bool now_connected) {
      if (connected != now_connected) {
        connected = now_connected;
        connected_contexts.fetch_add(now_connected ? 1 : -1, std::memory_order_acq_rel);
      }
    }

    /**
     * @brief Read the profile mask and slot count from a freshly opened driver. Caller holds the mutex.
     */
    void read_driver_info() {
      available_profiles = driver->available_profiles();
      maximum_controllers = driver->maximum_controllers();
    }

    std::atomic<bool> stopping {false};  ///< Tells the feedback thread to exit.
    std::thread worker;  ///< Feedback poll and recovery thread.

    /**
     * @brief Mark a slot active and wake the worker. Caller holds the mutex.
     *
     * @param slot Slot that now holds a controller.
     */
    void activate(slot_t &slot) {
      slot.active = true;
      ++active_count;
      wake.notify_all();
    }

    /**
     * @brief Clear a slot. Caller holds the mutex.
     *
     * @param slot Slot to clear.
     */
    void deactivate(slot_t &slot) {
      if (slot.active) {
        --active_count;
      }
      slot = {};
    }

    /**
     * @brief Note a driver status from a submit on a slot.
     *
     * @param nr Slot.
     * @param status Win32 status from the driver.
     * @param what Operation name for the log.
     */
    void observe(const int nr, const DWORD status, const std::string_view what) {
      auto &slot = slots[nr];
      if (status == ERROR_SUCCESS) {
        slot.warned_submit = false;
        return;
      }
      // Per controller (removed by the system, slot not ready or stopping): recreate it. A dead control device
      // also lands here, and recreate() reconnects for that.
      if (status == ERROR_DEVICE_REMOVED || status == ERROR_NOT_FOUND || status == ERROR_NOT_READY || is_dead_handle(status)) {
        if (!slot.needs_recreate) {
          BOOST_LOG(info) << "Virtual gamepad "sv << nr << " was removed by the system; recreating it"sv;
        }
        slot.needs_recreate = true;
        return;
      }
      if (!slot.warned_submit) {
        slot.warned_submit = true;
        BOOST_LOG(warning) << "Couldn't send gamepad "sv << what << " to the virtual gamepad driver ["sv << util::hex(status).to_string_view() << ']';
      }
    }

    /**
     * @brief Reopen the driver after its control device went away (driver restart or update).
     *
     * The old handle is closed, which releases its controllers; every active slot is created again
     * on the new handle by the recovery path. Caller holds the mutex.
     *
     * @return True when a new connection is open.
     */
    bool reconnect() {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_reconnect < reconnect_interval) {
        return false;
      }
      last_reconnect = now;

      driver.reset();  // The control device is exclusive: close the stale handle before opening a new one.
      driver = make_driver();
      if (driver->connect() != ERROR_SUCCESS) {
        set_connected(false);
        return false;
      }
      set_connected(true);
      read_driver_info();
      for (auto &slot : slots) {
        if (slot.active) {
          slot.needs_recreate = true;
          slot.recreate_polls = 0;
        }
      }
      BOOST_LOG(info) << "Reconnected to the virtual gamepad driver"sv;
      return true;
    }

    /**
     * @brief Try once to create a removed controller again and replay its state.
     *
     * @param nr Slot.
     */
    void recreate(const int nr) {
      auto &slot = slots[nr];
      std::ignore = driver->destroy_controller(static_cast<std::uint32_t>(nr));
      const auto status = driver->create_controller(static_cast<std::uint32_t>(nr), slot.profile);
      if (status != ERROR_SUCCESS) {
        // Only a dead control device needs a new connection; reconnecting drops every other pad.
        if (is_dead_handle(status) && reconnect()) {
          return;
        }
        // Keep trying for as long as the client keeps the controller: fast at first, then once a second.
        if (slot.recreate_polls == fast_recreate_attempts) {
          BOOST_LOG(error) << "Virtual gamepad "sv << nr << " could not be recreated yet ["sv << util::hex(status).to_string_view() << "]; retrying every second"sv;
        }
        return;
      }

      slot.needs_recreate = false;
      slot.recreate_polls = 0;
      slot.feedback = {};
      slot.reset_touch();
      if (slot.last_input) {
        std::ignore = driver->submit_input_state(*slot.last_input);
      }
      if (slot.last_battery) {
        std::ignore = driver->submit_battery_state(*slot.last_battery);
      }
      slot.request_motion();
      BOOST_LOG(info) << "Virtual gamepad "sv << nr << " recreated as "sv << display_name(slot.profile);
    }

    /**
     * @brief Poll every active slot for feedback and recover removed controllers until stopped.
     */
    void run() {
      std::unique_lock lock {mutex};
      while (!stopping.load(std::memory_order_acquire)) {
        if (active_count == 0) {
          wake.wait(lock, [this]() {
            return stopping.load(std::memory_order_acquire) || active_count > 0;
          });
          continue;
        }

        lock.unlock();
        std::this_thread::sleep_for(poll_interval);
        lock.lock();

        for (int nr = 0; nr < MAX_GAMEPADS; ++nr) {
          auto &slot = slots[nr];
          if (!slot.active) {
            continue;
          }
          if (slot.needs_recreate) {
            ++slot.recreate_polls;
            if (slot.recreate_polls <= fast_recreate_attempts || slot.recreate_polls % slow_recreate_interval == 0) {
              recreate(nr);
            }
            continue;
          }

          // Keep a held stick or trigger streaming, as a real controller does.
          if (const auto now = std::chrono::steady_clock::now(); slot.last_input && now - slot.last_input_sent >= keepalive_interval && input_needs_keepalive(*slot.last_input, slot.profile)) {
            slot.last_input_sent = now;
            observe(nr, driver->submit_input_state(*slot.last_input), "input"sv);
          }

          for (int drained = 0; drained < feedback_drain_per_poll; ++drained) {
            lvg::feedback_event event {};
            const auto status = driver->poll_feedback(static_cast<std::uint32_t>(nr), &event);
            if (status == ERROR_NO_MORE_ITEMS) {
              break;
            }
            if (status != ERROR_SUCCESS) {
              observe(nr, status, "feedback poll"sv);
              break;
            }
            if (!slot.feedback_queue) {
              continue;
            }
            for (auto &message : decode_feedback(event, slot.client_relative_index, slot.feedback)) {
              slot.feedback_queue->raise(std::move(message));
            }
          }
        }
      }
    }
  };

  context_t::context_t(std::unique_ptr<impl_t> impl):
      impl {std::move(impl)} {
    this->impl->worker = std::thread {[raw = this->impl.get()]() {
      raw->run();
    }};
  }

  context_t::~context_t() {
    {
      // Under the mutex, or a notify between the worker's predicate check and its wait is lost.
      std::lock_guard lock {impl->mutex};
      impl->stopping.store(true, std::memory_order_release);
    }
    impl->wake.notify_all();
    if (impl->worker.joinable()) {
      impl->worker.join();
    }

    // Closing the handle releases every slot, but destroying them first keeps removal ordered.
    std::lock_guard lock {impl->mutex};
    for (int nr = 0; nr < MAX_GAMEPADS; ++nr) {
      if (impl->slots[nr].active) {
        std::ignore = impl->driver->destroy_controller(static_cast<std::uint32_t>(nr));
      }
    }
    impl->driver.reset();  // Closing the handle releases anything left.
    impl->set_connected(false);
    live_contexts.fetch_sub(1, std::memory_order_acq_rel);
  }

  std::unique_ptr<context_t> context_t::create() {
    auto impl = std::make_unique<impl_t>();
    impl->driver = make_driver();
    // A capability probe may hold the exclusive device for an instant; give it a moment rather than give up.
    auto status = impl->driver->connect();
    for (int attempt = 0; attempt < 10 && status == ERROR_SHARING_VIOLATION; ++attempt) {
      std::this_thread::sleep_for(20ms);
      impl->driver = make_driver();
      status = impl->driver->connect();
    }
    if (status != ERROR_SUCCESS) {
      BOOST_LOG(info) << "Virtual gamepad driver (libvirtualgamepad) is not available ["sv << util::hex(status).to_string_view() << ']';
      return nullptr;
    }
    impl->read_driver_info();
    if (impl->maximum_controllers < MAX_GAMEPADS) {
      BOOST_LOG(warning) << "Virtual gamepad driver supports only "sv << impl->maximum_controllers << " controllers"sv;
    }
    impl->set_connected(true);
    live_contexts.fetch_add(1, std::memory_order_acq_rel);
    BOOST_LOG(info) << "Using the libvirtualgamepad driver for virtual gamepads"sv;
    return std::unique_ptr<context_t> {new context_t {std::move(impl)}};
  }

  int context_t::alloc(const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue) {
    const auto nr = id.globalIndex;
    std::lock_guard lock {impl->mutex};

    // Pick the profile against the driver's current mask and slot count. Done again after a reconnect,
    // because a restarted (or updated) driver may offer something different.
    const auto choose = [&]() -> std::optional<profile_choice_t> {
      if (nr < 0 || nr >= MAX_GAMEPADS || static_cast<std::uint32_t>(nr) >= impl->maximum_controllers) {
        BOOST_LOG(warning) << "Gamepad "sv << nr << " is beyond the virtual gamepad driver's controller limit"sv;
        return std::nullopt;
      }
      auto picked = select_profile(config::input.gamepad, metadata, config::input.motion_as_ds4, config::input.touchpad_as_ds4, impl->available_profiles);
      if (!picked) {
        BOOST_LOG(error) << "The virtual gamepad driver offers no controller profiles"sv;
      }
      return picked;
    };

    auto choice = choose();
    if (!choice) {
      return -1;
    }

    if (auto &slot = impl->slots[nr]; slot.active) {
      std::ignore = impl->driver->destroy_controller(static_cast<std::uint32_t>(nr));
      impl->deactivate(slot);
    }

    // Creation returns ERROR_BUSY until PnP has removed a previous controller in this slot. Don't wait
    // here: alloc runs on the input thread. The worker creates it once the slot is free.
    auto status = impl->driver->create_controller(static_cast<std::uint32_t>(nr), choice->profile);
    if (is_dead_handle(status) && impl->reconnect()) {
      // The driver restarted while no controller was using it.
      choice = choose();
      if (!choice) {
        return -1;
      }
      status = impl->driver->create_controller(static_cast<std::uint32_t>(nr), choice->profile);
    }
    if (status != ERROR_SUCCESS && status != ERROR_BUSY) {
      BOOST_LOG(error) << "Couldn't create virtual gamepad "sv << nr << " ["sv << util::hex(status).to_string_view() << ']';
      return -1;
    }
    BOOST_LOG(info) << "Gamepad "sv << nr << " will be "sv << display_name(choice->profile) << " ("sv << choice->reason << ')';

    auto &slot = impl->slots[nr];
    slot.profile = choice->profile;
    slot.client_relative_index = id.clientRelativeIndex;
    slot.feedback_queue = std::move(feedback_queue);
    slot.wants_motion = profile_has_motion(choice->profile) && (metadata.capabilities & (LI_CCAP_ACCEL | LI_CCAP_GYRO));
    slot.needs_recreate = status == ERROR_BUSY;
    impl->activate(slot);
    slot.request_motion();

    if (profile_has_touchpad(choice->profile) && !(metadata.capabilities & LI_CCAP_TOUCHPAD)) {
      BOOST_LOG(info) << "Gamepad "sv << nr << " has no touchpad on the client; the virtual touchpad stays idle"sv;
    }
    if (profile_has_motion(choice->profile) && !slot.wants_motion) {
      BOOST_LOG(info) << "Gamepad "sv << nr << " has no motion sensors on the client; the virtual sensors stay idle"sv;
    }
    return 0;
  }

  int context_t::rebind(const gamepad_id_t &id, feedback_queue_t feedback_queue) {
    const auto nr = id.globalIndex;
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return -1;
    }
    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active) {
      return -1;
    }
    slot.client_relative_index = id.clientRelativeIndex;
    slot.feedback_queue = std::move(feedback_queue);
    slot.feedback = {};
    slot.request_motion();
    return 0;
  }

  void context_t::free(const int nr) {
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return;
    }
    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active) {
      return;
    }
    if (const auto status = impl->driver->destroy_controller(static_cast<std::uint32_t>(nr)); status != ERROR_SUCCESS && status != ERROR_NOT_FOUND) {
      BOOST_LOG(warning) << "Couldn't remove virtual gamepad "sv << nr << " ["sv << util::hex(status).to_string_view() << ']';
    }
    impl->deactivate(slot);
  }

  void context_t::update(const int nr, const gamepad_state_t &state) {
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return;
    }
    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active) {
      return;
    }
    slot.last_input = make_input_state(static_cast<std::uint32_t>(nr), state, slot.profile, config::input.ds4_back_as_touchpad_click);
    if (slot.needs_recreate) {
      return;
    }
    slot.last_input_sent = std::chrono::steady_clock::now();
    impl->observe(nr, impl->driver->submit_input_state(*slot.last_input), "input"sv);
  }

  void context_t::touch(const gamepad_touch_t &touch) {
    const auto nr = touch.id.globalIndex;
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return;
    }
    const auto event = to_touch_event(touch.eventType);
    if (!event) {
      return;
    }

    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active || slot.needs_recreate || !profile_has_touchpad(slot.profile)) {
      return;
    }

    auto x = touch.x;
    auto event_type = *event;
    std::uint8_t contact = 0;
    const bool steam = slot.profile == lvg::profile::steam_controller;
    if (event_type == lvg::touch_event::cancel_all) {
      slot.reset_touch();
    } else if (event_type == lvg::touch_event::down) {
      if (const auto existing = slot.contact_of_pointer.find(touch.pointerId); existing != slot.contact_of_pointer.end()) {
        contact = existing->second;
        if (steam && slot.contact_owner[contact] != touch.pointerId) {
          return;  // Another finger drives this pad.
        }
      } else if (steam) {
        // One client surface covers both Steam Controller pads: the left half is the left pad. Only the
        // first finger on a pad drives it; later fingers just keep it held.
        contact = x >= 0.5f ? 1 : 0;
        slot.contact_of_pointer[touch.pointerId] = contact;
        if (slot.pointers_on_contact[contact]++ > 0) {
          return;
        }
        slot.contact_owner[contact] = touch.pointerId;
      } else if (slot.free_contacts & 0x1) {
        contact = 0;
        slot.free_contacts &= ~0x1;
        slot.contact_of_pointer[touch.pointerId] = contact;
      } else if (slot.free_contacts & 0x2) {
        contact = 1;
        slot.free_contacts &= ~0x2;
        slot.contact_of_pointer[touch.pointerId] = contact;
      } else {
        return;  // Both contacts are down already.
      }
    } else {
      const auto existing = slot.contact_of_pointer.find(touch.pointerId);
      if (existing == slot.contact_of_pointer.end()) {
        return;  // A move or release for a pointer that never went down.
      }
      contact = existing->second;
      const bool owner = !steam || slot.contact_owner[contact] == touch.pointerId;
      if (event_type == lvg::touch_event::up || event_type == lvg::touch_event::cancel) {
        slot.contact_of_pointer.erase(existing);
        if (steam) {
          // The pad stays down while another finger still holds it; that finger drives it from now on.
          if (slot.pointers_on_contact[contact] > 0 && --slot.pointers_on_contact[contact] > 0) {
            if (owner) {
              for (const auto &[pointer, pad] : slot.contact_of_pointer) {
                if (pad == contact) {
                  slot.contact_owner[contact] = pointer;
                  break;
                }
              }
            }
            return;
          }
        } else {
          slot.free_contacts |= static_cast<std::uint8_t>(1u << contact);
        }
      } else if (!owner) {
        return;  // Another finger drives this pad.
      }
    }

    if (steam) {
      x = std::clamp(contact ? (x - 0.5f) * 2.0f : x * 2.0f, 0.0f, 1.0f);
    }

    auto request = make_request<lvg::touch_state_request>();
    request.controller_id = static_cast<std::uint32_t>(nr);
    request.contact_index = contact;
    request.event_type = static_cast<std::uint8_t>(event_type);
    request.x = to_normalized_touch(x);
    request.y = to_normalized_touch(touch.y);
    request.pressure = to_normalized_touch(touch.pressure);
    impl->observe(nr, impl->driver->submit_touch_state(request), "touch"sv);
  }

  void context_t::motion(const gamepad_motion_t &motion) {
    const auto nr = motion.id.globalIndex;
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return;
    }

    lvg::motion_kind kind;
    if (motion.motionType == LI_MOTION_TYPE_ACCEL) {
      kind = lvg::motion_kind::accelerometer;
    } else if (motion.motionType == LI_MOTION_TYPE_GYRO) {
      kind = lvg::motion_kind::gyroscope;
    } else {
      return;
    }

    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active || slot.needs_recreate || !profile_has_motion(slot.profile)) {
      return;
    }

    auto request = make_request<lvg::motion_state_request>();
    request.controller_id = static_cast<std::uint32_t>(nr);
    request.motion_type = static_cast<std::uint8_t>(kind);
    request.x_milli = to_milli_units(motion.x);
    request.y_milli = to_milli_units(motion.y);
    request.z_milli = to_milli_units(motion.z);
    impl->observe(nr, impl->driver->submit_motion_state(request), "motion"sv);
  }

  void context_t::battery(const gamepad_battery_t &battery) {
    const auto nr = battery.id.globalIndex;
    if (nr < 0 || nr >= MAX_GAMEPADS) {
      return;
    }

    std::lock_guard lock {impl->mutex};
    auto &slot = impl->slots[nr];
    if (!slot.active || !profile_has_motion(slot.profile)) {
      return;
    }

    auto request = make_request<lvg::battery_state_request>();
    request.controller_id = static_cast<std::uint32_t>(nr);
    request.percent = battery.percentage == LI_BATTERY_PERCENTAGE_UNKNOWN ? 0xFFu : std::min<std::uint8_t>(battery.percentage, 100);
    request.flags = static_cast<std::uint8_t>(to_battery_state(battery.state));
    slot.last_battery = request;
    if (slot.needs_recreate) {
      return;
    }
    impl->observe(nr, impl->driver->submit_battery_state(request), "battery"sv);
  }

  std::vector<supported_gamepad_t> context_t::supported_gamepads() const {
    std::lock_guard lock {impl->mutex};
    return vgamepad::supported_gamepads(impl->available_profiles);
  }
}  // namespace platf::vgamepad
