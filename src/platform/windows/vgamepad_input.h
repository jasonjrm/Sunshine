/**
 * @file src/platform/windows/vgamepad_input.h
 * @brief Declarations for the libvirtualgamepad (VHF) Windows gamepad backend.
 */
#pragma once

// standard includes
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <libvirtualgamepad/protocol.h>

// local includes
#include "src/platform/common.h"

namespace platf::vgamepad {
  /**
   * @brief Driver profile chosen for a newly arrived gamepad.
   */
  struct profile_choice_t {
    lvg::profile profile;  ///< Driver profile to create.
    std::string_view reason;  ///< Why this profile was chosen, for the log.
  };

  /**
   * @brief Map a Sunshine gamepad profile name to a driver profile.
   *
   * `x360` maps to Xbox Series because VHF cannot create an XUSB device.
   *
   * @param name Sunshine profile name such as `ds5` or `xseries`.
   * @return Driver profile, or no value for names the driver cannot create.
   */
  std::optional<lvg::profile> profile_for_name(std::string_view name);

  /**
   * @brief Map a client-reported controller model to a driver profile.
   *
   * The model must belong to the reported family, so a client cannot pair a PlayStation model
   * with the Xbox family. Xbox 360 maps to Xbox Series because VHF cannot create an XUSB device.
   *
   * @param metadata Controller family and model reported by the client.
   * @return Driver profile, or no value when the client reported no model or a mismatched one.
   */
  std::optional<lvg::profile> profile_for_model(const gamepad_arrival_t &metadata);

  /**
   * @brief Choose the driver profile for a gamepad.
   *
   * Automatic selection prefers the client-reported model, then the controller family.
   * When the preferred profile is missing from the driver, the closest available one is used
   * (DualSense and DualShock 4 for each other, Xbox Series and Xbox One for each other), then
   * Xbox Series, Xbox One, or any profile the driver has.
   *
   * @param configured Configured `gamepad` option, `auto` for client-reported selection.
   * @param metadata Controller type and capabilities reported by the client.
   * @param motion_as_ds4 Whether an unknown controller with motion sensors becomes a DualSense.
   * @param touchpad_as_ds4 Whether an unknown controller with a touchpad becomes a DualSense.
   * @param available Driver profiles the installed driver can create (`lvg::profile_bit` mask).
   * @return Profile and the reason it was chosen; no value when the driver offers no profile at all.
   */
  std::optional<profile_choice_t> select_profile(std::string_view configured, const gamepad_arrival_t &metadata, bool motion_as_ds4, bool touchpad_as_ds4, lvg::profile_mask_t available);

  /**
   * @brief Check whether a driver profile accepts motion and battery state.
   *
   * @param profile Driver profile.
   * @return True for the PlayStation, Switch Pro and Steam Controller profiles.
   */
  bool profile_has_motion(lvg::profile profile);

  /**
   * @brief Check whether a driver profile has a touchpad.
   *
   * @param profile Driver profile.
   * @return True for the PlayStation and Steam Controller profiles.
   */
  bool profile_has_touchpad(lvg::profile profile);

  /**
   * @brief Build the driver input report for a client gamepad state.
   *
   * The driver's button bits and positive-up axes match Moonlight's, so this is a field copy.
   *
   * @param controller_id Driver slot.
   * @param state Client gamepad state.
   * @param profile Driver profile of the slot.
   * @param back_as_touchpad_click Also press the touchpad when Back is pressed on a touchpad profile.
   * @return Input request ready to submit.
   */
  lvg::input_state_request make_input_state(std::uint32_t controller_id, const gamepad_state_t &state, lvg::profile profile, bool back_as_touchpad_click);

  /**
   * @brief Check whether an input report should be resent while it stays unchanged.
   *
   * The driver sends a report only when input changes, but real controllers stream continuously and
   * Steam's stick-to-mouse moves the pointer once per report. A held stick or trigger has to keep reports flowing.
   *
   * @param input Last input submitted for the gamepad.
   * @param profile Driver profile; the Steam Controller profile streams from the driver itself.
   * @return True when a stick or trigger is off neutral on a profile that needs host-side repeats.
   */
  bool input_needs_keepalive(const lvg::input_state_request &input, lvg::profile profile);

  /**
   * @brief Translate a Moonlight touch event type to the driver's.
   *
   * @param li_event Moonlight `LI_TOUCH_EVENT_*` value.
   * @return Driver touch event, or no value for events the driver has no equivalent for.
   */
  std::optional<lvg::touch_event> to_touch_event(std::uint8_t li_event);

  /**
   * @brief Translate a Moonlight battery state to the driver's.
   *
   * @param li_state Moonlight `LI_BATTERY_STATE_*` value.
   * @return Driver battery state.
   */
  lvg::battery_state to_battery_state(std::uint8_t li_state);

  /**
   * @brief Convert a motion sample to the driver's signed milli-units.
   *
   * @param value Accelerometer m/s^2 or gyroscope deg/s.
   * @return Value times 1000, saturated; 0 for NaN.
   */
  std::int32_t to_milli_units(float value);

  /**
   * @brief Convert a 0..1 touch coordinate or pressure to the driver's 0..65535 range.
   *
   * @param value Normalized value from the client.
   * @return Clamped 16-bit value; 0 for NaN.
   */
  std::uint16_t to_normalized_touch(float value);

  /**
   * @brief Last feedback forwarded for one gamepad, used to drop unchanged repeats.
   */
  struct feedback_state_t {
    std::optional<std::pair<std::uint16_t, std::uint16_t>> rumble;  ///< Last main-motor rumble.
    std::optional<std::pair<std::uint16_t, std::uint16_t>> trigger_rumble;  ///< Last trigger rumble.
    std::optional<std::array<std::uint8_t, 3>> rgb;  ///< Last lightbar colour.
    std::optional<std::uint8_t> player_leds;  ///< Last player LED mask.
    std::optional<std::array<std::uint8_t, 22>> trigger_effects;  ///< Last adaptive-trigger programs (mode + 10 bytes, per side).
  };

  /**
   * @brief Translate one driver feedback event into client feedback messages.
   *
   * Only values that changed since the previous event are returned.
   *
   * @param event Feedback event polled from the driver.
   * @param client_index Client-relative controller index for the messages.
   * @param state Last forwarded values for this gamepad; updated in place.
   * @return Messages to raise on the gamepad's feedback queue.
   */
  std::vector<gamepad_feedback_msg_t> decode_feedback(const lvg::feedback_event &event, std::uint16_t client_index, feedback_state_t &state);

  /**
   * @brief The calls the backend makes on the driver; production wraps `lvg::client`, tests use a fake.
   *
   * Calls are serialised by the caller, as `lvg::client` requires. Every call returns a Win32 status.
   */
  class driver_t {
  public:
    virtual ~driver_t() = default;

    /**
     * @brief Open the driver's control device.
     *
     * @return ERROR_SUCCESS or a Win32 error.
     */
    virtual DWORD connect() = 0;

    /**
     * @brief Profiles the driver can create.
     *
     * @return `lvg::profile_bit` mask.
     */
    virtual lvg::profile_mask_t available_profiles() const = 0;

    /**
     * @brief Number of controller slots the driver offers.
     *
     * @return Slot count.
     */
    virtual std::uint32_t maximum_controllers() const = 0;

    /**
     * @brief Create a controller in a slot.
     *
     * @param controller_id Slot.
     * @param profile Driver profile.
     * @return ERROR_SUCCESS, ERROR_BUSY while PnP removes a previous controller, or a Win32 error.
     */
    virtual DWORD create_controller(std::uint32_t controller_id, lvg::profile profile) = 0;

    /**
     * @brief Remove the controller in a slot.
     *
     * @param controller_id Slot.
     * @return ERROR_SUCCESS, ERROR_NOT_FOUND, or a Win32 error.
     */
    virtual DWORD destroy_controller(std::uint32_t controller_id) = 0;

    /**
     * @brief Submit buttons, sticks and triggers.
     *
     * @param input Input report.
     * @return Win32 status.
     */
    virtual DWORD submit_input_state(const lvg::input_state_request &input) = 0;

    /**
     * @brief Submit a touchpad contact.
     *
     * @param input Touch report.
     * @return Win32 status.
     */
    virtual DWORD submit_touch_state(const lvg::touch_state_request &input) = 0;

    /**
     * @brief Submit a motion sample.
     *
     * @param input Motion report.
     * @return Win32 status.
     */
    virtual DWORD submit_motion_state(const lvg::motion_state_request &input) = 0;

    /**
     * @brief Submit the battery state.
     *
     * @param input Battery report.
     * @return Win32 status.
     */
    virtual DWORD submit_battery_state(const lvg::battery_state_request &input) = 0;

    /**
     * @brief Take the next feedback event for a slot without blocking.
     *
     * @param controller_id Slot.
     * @param event Output event.
     * @return ERROR_SUCCESS, ERROR_NO_MORE_ITEMS when nothing is pending, or a Win32 error.
     */
    virtual DWORD poll_feedback(std::uint32_t controller_id, lvg::feedback_event *event) = 0;
  };

  /**
   * @brief Factory that makes the driver the backend uses.
   */
  using driver_factory_t = std::function<std::unique_ptr<driver_t>()>;

  namespace testing {
    /**
     * @brief Replace the driver the backend creates, for tests.
     *
     * @param factory Factory to use; an empty function restores the real driver.
     */
    void set_driver_factory(driver_factory_t factory);
  }  // namespace testing

  /**
   * @brief Check whether a configured `gamepad` option can use controller touch, motion and battery events.
   *
   * These share one client capability flag (`platform_caps::controller_touch`).
   *
   * @param configured Configured `gamepad` option.
   * @return True for `auto` and for profiles with a touchpad or motion sensors.
   */
  bool configured_gamepad_has_controller_extensions(std::string_view configured);

  /**
   * @brief Gamepad choices for the web UI and option validation.
   *
   * @param available Driver profile mask; no value lists every choice as enabled, 0 lists every choice
   *                  as disabled because the driver is missing.
   * @return `auto` plus every Sunshine profile name with its availability.
   */
  std::vector<supported_gamepad_t> supported_gamepads(std::optional<lvg::profile_mask_t> available);

  /**
   * @brief Check whether the libvirtualgamepad driver is installed and running.
   *
   * @return True when its control device can be opened.
   */
  bool driver_available();

  /**
   * @brief Owner of the driver connection and every gamepad created through it.
   */
  class context_t {
  public:
    /**
     * @brief Connect to the installed driver.
     *
     * @return Context, or nullptr when the driver is not installed or not running.
     */
    static std::unique_ptr<context_t> create();

    ~context_t();
    context_t(const context_t &) = delete;
    context_t &operator=(const context_t &) = delete;

    /**
     * @brief Create a virtual gamepad for a client controller.
     *
     * @param id Global and client-relative indexes.
     * @param metadata Client-reported type and capabilities.
     * @param feedback_queue Queue for rumble, LED and trigger feedback back to the client.
     * @return 0 on success, -1 on failure.
     */
    int alloc(const gamepad_id_t &id, const gamepad_arrival_t &metadata, feedback_queue_t feedback_queue);

    /**
     * @brief Route an existing gamepad's feedback to a resumed client.
     *
     * @param id Global and client-relative indexes.
     * @param feedback_queue Queue of the resumed client.
     * @return 0 on success, -1 when the gamepad does not exist.
     */
    int rebind(const gamepad_id_t &id, feedback_queue_t feedback_queue);

    /**
     * @brief Remove a virtual gamepad.
     *
     * @param nr Global gamepad index.
     */
    void free(int nr);

    /**
     * @brief Submit buttons, sticks and triggers.
     *
     * @param nr Global gamepad index.
     * @param state Client gamepad state.
     */
    void update(int nr, const gamepad_state_t &state);

    /**
     * @brief Submit a touchpad event.
     *
     * @param touch Client touch event.
     */
    void touch(const gamepad_touch_t &touch);

    /**
     * @brief Submit a motion sensor sample.
     *
     * @param motion Client motion event.
     */
    void motion(const gamepad_motion_t &motion);

    /**
     * @brief Submit the client controller's battery state.
     *
     * @param battery Client battery event.
     */
    void battery(const gamepad_battery_t &battery);

    /**
     * @brief Gamepad choices this driver can create, for the web UI.
     *
     * @return `auto` plus every Sunshine profile name with its availability.
     */
    std::vector<supported_gamepad_t> supported_gamepads() const;

  private:
    struct impl_t;
    explicit context_t(std::unique_ptr<impl_t> impl);
    std::unique_ptr<impl_t> impl;
  };
}  // namespace platf::vgamepad
