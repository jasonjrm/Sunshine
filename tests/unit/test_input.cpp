/**
 * @file tests/unit/test_input.cpp
 * @brief Tests for input packet validation, batching, and keyboard translation in the common input layer.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// lib includes
extern "C" {
#include <moonlight-common-c/src/Input.h>
}

// local includes
#include "src/config.h"
#include "src/input.h"
#include "src/utility.h"
#include "src/video.h"

#ifdef _WIN32
  // platform includes
  #include <Windows.h>

  // standard includes
  #include <deque>
  #include <functional>
  #include <map>
  #include <mutex>
  #include <optional>

  // local includes
  #include "src/platform/windows/vgamepad_input.h"

namespace platf::tests {
  void set_send_input_hook(std::function<void(const INPUT &)> hook);
}  // namespace platf::tests
#endif

namespace {
  /**
   * @brief Protocol metadata for a fixed-size input packet.
   */
  struct input_packet_spec_t {
    std::uint32_t magic;  ///< Packet type identifier.
    std::size_t size;  ///< Complete fixed packet size.
  };

  /**
   * @brief Create raw input bytes with a caller-selected header and buffer size.
   *
   * @param magic Packet type identifier.
   * @param declared_size Packet size declared after the size field.
   * @param actual_size Number of bytes available in the packet buffer.
   * @return Raw packet bytes.
   */
  std::vector<std::uint8_t> make_input_packet(std::uint32_t magic, std::uint32_t declared_size, std::size_t actual_size) {
    std::vector<std::uint8_t> packet(actual_size);
    const NV_INPUT_HEADER header {
      util::endian::big(declared_size),
      util::endian::little(magic),
    };
    if (!packet.empty()) {
      std::memcpy(packet.data(), &header, std::min(packet.size(), sizeof(header)));
    }
    return packet;
  }

  /**
   * @brief Verify batching a repeated packet around a potentially different packet.
   *
   * @tparam Packet Fixed-size protocol packet type.
   * @param original Packet repeated before and after the different packet.
   * @param different Packet that may introduce a batching boundary.
   * @param magic Protocol identifier shared by the packets.
   * @param expected Expected number of dispatched packets.
   */
  template<class Packet>
  void expect_packet_dispatches(Packet original, Packet different, std::uint32_t magic, std::size_t expected) {
    SCOPED_TRACE(magic);
    auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "packet-batching");
    ASSERT_NE(stream_input, nullptr);
    std::size_t dispatch_count = 0;
    input::testing::set_input_packet_hook([magic, &dispatch_count](std::uint32_t dispatched_magic) {
      EXPECT_EQ(dispatched_magic, magic);
      ++dispatch_count;
    });
    for (auto packet : {original, different, original}) {
      packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
      packet.header.magic = util::endian::little(magic);
      std::vector<std::uint8_t> bytes(sizeof(packet));
      std::memcpy(bytes.data(), &packet, sizeof(packet));
      input::passthrough(stream_input, std::move(bytes));
    }
    input::testing::process_queued_messages(stream_input);
    input::testing::set_input_packet_hook({});
    EXPECT_EQ(dispatch_count, expected);
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  }

  /**
   * @brief Fixture that installs a platform input backend with virtual gamepads disabled.
   */
  class InputSessionTest: public ::testing::Test {
  protected:
    /**
     * @brief Preserve configuration and install a platform backend that never creates gamepads.
     */
    void SetUp() override {
      original_input_ = config::input;
      config::input.controller = true;
      config::input.mouse = true;
      config::input.gamepad = "xseries";
      // Keep the tests independent of an installed libvirtualgamepad driver.
      config::input.gamepad_driver = config::GAMEPAD_DRIVER_NONE;

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      input::testing::set_platform_input(std::move(platform_input));
    }

    /**
     * @brief Destroy retained test sessions and restore configuration.
     */
    void TearDown() override {
      input::testing::set_input_packet_hook({});
      input::testing::set_input_task_sink({});
      input::testing::reset_keyboard_state();
      input::testing::set_keyboard_sink({});
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      config::input = std::move(original_input_);
    }

  private:
    config::input_t original_input_;  ///< Input configuration restored after each test.
  };
}  // namespace

TEST(InputPacketValidationTest, RejectsEveryBufferShorterThanTheHeader) {
  for (std::size_t actual_size = 0; actual_size < sizeof(NV_INPUT_HEADER); ++actual_size) {
    const auto packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), actual_size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "actual_size=" << actual_size;
  }
}

TEST(InputPacketValidationTest, RejectsDeclaredSizesOutsideTheAvailableBuffer) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  for (std::uint32_t declared_size = 0; declared_size < sizeof(std::uint32_t); ++declared_size) {
    const auto packet = make_input_packet(unknown_magic, declared_size, sizeof(NV_INPUT_HEADER));
    EXPECT_FALSE(input::testing::is_valid_input_packet(packet)) << "declared_size=" << declared_size;
  }

  const auto truncated_packet = make_input_packet(unknown_magic, sizeof(std::uint32_t) + 1, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet));

  const auto overflowing_size = make_input_packet(
    unknown_magic,
    std::numeric_limits<std::uint32_t>::max(),
    sizeof(NV_INPUT_HEADER)
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(overflowing_size));
}

TEST(InputPacketValidationTest, ValidatesUnicodePacketBoundsWithoutOverflow) {
  const auto empty_packet = make_input_packet(UTF8_TEXT_EVENT_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(empty_packet));

  constexpr std::uint32_t maximum_declared_size = sizeof(std::uint32_t) + UTF8_TEXT_EVENT_MAX_COUNT;
  const auto maximum_packet = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size,
    sizeof(std::uint32_t) + maximum_declared_size
  );
  EXPECT_TRUE(input::testing::is_valid_input_packet(maximum_packet));

  const auto oversized_text = make_input_packet(
    UTF8_TEXT_EVENT_MAGIC,
    maximum_declared_size + 1,
    sizeof(std::uint32_t) + maximum_declared_size + 1
  );
  EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_text));

  const auto truncated_text = make_input_packet(UTF8_TEXT_EVENT_MAGIC, maximum_declared_size, sizeof(NV_INPUT_HEADER));
  EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_text));
}

TEST(InputPacketValidationTest, EnforcesEveryFixedPacketSize) {
  constexpr std::array packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC_GEN5, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_DOWN_EVENT_MAGIC_GEN5, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {MOUSE_BUTTON_UP_EVENT_MAGIC_GEN5, sizeof(NV_MOUSE_BUTTON_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC_GEN5, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {KEY_DOWN_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {KEY_UP_EVENT_MAGIC, sizeof(NV_KEYBOARD_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC_GEN5, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_ARRIVAL_MAGIC, sizeof(SS_CONTROLLER_ARRIVAL_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_BATTERY_MAGIC, sizeof(SS_CONTROLLER_BATTERY_PACKET)},
  };

  for (const auto &[magic, size] : packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));
    const auto valid_packet = make_input_packet(magic, declared_size, size);
    EXPECT_TRUE(input::testing::is_valid_input_packet(valid_packet)) << "magic=" << magic;

    const auto trailing_bytes = make_input_packet(magic, declared_size, size + 8);
    EXPECT_TRUE(input::testing::is_valid_input_packet(trailing_bytes)) << "magic=" << magic;

    const auto wrong_declared_size = make_input_packet(magic, declared_size - 1, size);
    EXPECT_FALSE(input::testing::is_valid_input_packet(wrong_declared_size)) << "magic=" << magic;

    const auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(oversized_declared_size)) << "magic=" << magic;

    const auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    EXPECT_FALSE(input::testing::is_valid_input_packet(truncated_packet)) << "magic=" << magic;
  }
}

TEST(InputPacketValidationTest, PreservesUnknownPacketHandlingWithinDeclaredBounds) {
  constexpr std::uint32_t unknown_magic = 0x12345678;
  const auto packet = make_input_packet(unknown_magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER));
  EXPECT_TRUE(input::testing::is_valid_input_packet(packet));
}

TEST_F(InputSessionTest, RejectsMalformedBatchablePacketsAtQueueIngress) {
  ASSERT_FALSE(task_pool.running());
  const std::shared_ptr<input::input_t> empty_input;
  EXPECT_EQ(input::testing::queued_input_packet_count(empty_input), 0);

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "packet-validation-client");
  ASSERT_NE(stream_input, nullptr);

  auto short_header = make_input_packet(SS_PEN_MAGIC, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER) - 1);
  input::passthrough(stream_input, std::move(short_header));
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);

  constexpr std::array batchable_packet_specs {
    input_packet_spec_t {MOUSE_MOVE_REL_MAGIC_GEN5, sizeof(NV_REL_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {MOUSE_MOVE_ABS_MAGIC, sizeof(NV_ABS_MOUSE_MOVE_PACKET)},
    input_packet_spec_t {SCROLL_MAGIC_GEN5, sizeof(NV_SCROLL_PACKET)},
    input_packet_spec_t {SS_HSCROLL_MAGIC, sizeof(SS_HSCROLL_PACKET)},
    input_packet_spec_t {MULTI_CONTROLLER_MAGIC_GEN5, sizeof(NV_MULTI_CONTROLLER_PACKET)},
    input_packet_spec_t {SS_TOUCH_MAGIC, sizeof(SS_TOUCH_PACKET)},
    input_packet_spec_t {SS_PEN_MAGIC, sizeof(SS_PEN_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_TOUCH_MAGIC, sizeof(SS_CONTROLLER_TOUCH_PACKET)},
    input_packet_spec_t {SS_CONTROLLER_MOTION_MAGIC, sizeof(SS_CONTROLLER_MOTION_PACKET)},
  };

  std::size_t valid_packet_count = 0;
  for (const auto &[magic, size] : batchable_packet_specs) {
    const auto declared_size = static_cast<std::uint32_t>(size - sizeof(std::uint32_t));

    auto truncated_packet = make_input_packet(magic, declared_size, size - 1);
    input::passthrough(stream_input, std::move(truncated_packet));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto valid_packet = make_input_packet(magic, declared_size, size);
    input::passthrough(stream_input, std::move(valid_packet));
    ++valid_packet_count;
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;

    auto oversized_declared_size = make_input_packet(magic, declared_size + 1, size + 1);
    input::passthrough(stream_input, std::move(oversized_declared_size));
    EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), valid_packet_count) << "magic=" << magic;
  }
}

TEST_F(InputSessionTest, SerializesArrivalAndStatePacketsForOneController) {
  ASSERT_FALSE(task_pool.running());
  config::input.gamepad = "auto";

  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "simultaneous-controller-packets");
  ASSERT_NE(stream_input, nullptr);
  std::vector<std::shared_ptr<input::input_t>> scheduled;
  input::testing::set_input_task_sink([&](std::shared_ptr<input::input_t> input) {
    scheduled.push_back(std::move(input));
  });

  SS_CONTROLLER_ARRIVAL_PACKET arrival {};
  arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
  arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
  arrival.controllerNumber = 0;
  arrival.type = LI_CTYPE_NINTENDO;

  NV_MULTI_CONTROLLER_PACKET state {};
  state.header.size = util::endian::big<std::uint32_t>(sizeof(state) - sizeof(state.header.size));
  state.header.magic = util::endian::little(MULTI_CONTROLLER_MAGIC_GEN5);
  state.controllerNumber = 0;
  state.activeGamepadMask = 1;

  std::vector<std::uint8_t> arrival_bytes(sizeof(arrival));
  std::memcpy(arrival_bytes.data(), &arrival, sizeof(arrival));
  input::passthrough(stream_input, std::move(arrival_bytes));
  ASSERT_EQ(scheduled.size(), 1);
  EXPECT_EQ(scheduled.front(), stream_input);

  std::promise<void> arrival_started;
  std::promise<void> release_arrival;
  const auto release_signal = release_arrival.get_future().share();
  input::testing::set_input_packet_hook([&](std::uint32_t magic) {
    if (magic == SS_CONTROLLER_ARRIVAL_MAGIC) {
      arrival_started.set_value();
      release_signal.wait();
    }
  });

  std::jthread worker {input::testing::process_queued_messages, stream_input};
  const auto arrival_status = arrival_started.get_future().wait_for(std::chrono::seconds {5});
  if (arrival_status != std::future_status::ready) {
    release_arrival.set_value();
    worker.join();
    FAIL() << "Controller arrival packet did not reach the dispatch hook";
  }

  std::vector<std::uint8_t> state_bytes(sizeof(state));
  std::memcpy(state_bytes.data(), &state, sizeof(state));
  input::passthrough(stream_input, std::move(state_bytes));
  EXPECT_EQ(scheduled.size(), 1);
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 1);

  auto other_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "independent-input-stream");
  if (!other_input) {
    release_arrival.set_value();
    worker.join();
    FAIL() << "Could not create independent input stream";
  }
  input::passthrough(other_input, make_input_packet(0x12345678, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER)));
  EXPECT_EQ(scheduled.size(), 2);
  if (scheduled.size() == 2) {
    EXPECT_EQ(scheduled.back(), other_input);
  }
  release_arrival.set_value();
  worker.join();
  input::testing::set_input_packet_hook({});
  input::testing::process_queued_messages(other_input);

  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  EXPECT_EQ(input::testing::queued_input_packet_count(other_input), 0);
  // Virtual gamepads are disabled, so the arrival must not allocate a gamepad.
  EXPECT_EQ(input::testing::gamepad_id(stream_input, 0), -1);
}

TEST_F(InputSessionTest, YieldsAfterBoundedPacketBatch) {
  ASSERT_FALSE(task_pool.running());
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "bounded-input-batch");
  ASSERT_NE(stream_input, nullptr);

  std::vector<std::shared_ptr<input::input_t>> scheduled;
  input::testing::set_input_task_sink([&](std::shared_ptr<input::input_t> input) {
    scheduled.push_back(std::move(input));
  });

  constexpr std::uint32_t unknown_magic = 0x12345678;
  constexpr std::size_t packet_count = 33;
  for (std::size_t n = 0; n < packet_count; ++n) {
    input::passthrough(stream_input, make_input_packet(unknown_magic, sizeof(std::uint32_t), sizeof(NV_INPUT_HEADER)));
  }
  ASSERT_EQ(scheduled.size(), 1);

  input::testing::process_queued_messages(scheduled.front());
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 1);
  ASSERT_EQ(scheduled.size(), 2);
  input::testing::process_queued_messages(scheduled.back());
  EXPECT_EQ(input::testing::queued_input_packet_count(stream_input), 0);
  EXPECT_EQ(scheduled.size(), 2);
}

TEST_F(InputSessionTest, BatchesContinuousPacketsWithoutCrossingStateChanges) {
  ASSERT_FALSE(task_pool.running());
  config::input.mouse = false;
  config::input.controller = false;
  config::input.native_pen_touch = false;
  input::testing::set_input_task_sink([](std::shared_ptr<input::input_t>) {
  });

  NV_MULTI_CONTROLLER_PACKET controller {};
  expect_packet_dispatches(controller, controller, MULTI_CONTROLLER_MAGIC_GEN5, 1);
  auto changed_controller = controller;
  changed_controller.controllerNumber = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC_GEN5, 2);
  changed_controller = controller;
  changed_controller.activeGamepadMask = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC_GEN5, 3);
  changed_controller = controller;
  changed_controller.buttonFlags = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC_GEN5, 3);
  changed_controller = controller;
  changed_controller.buttonFlags2 = 1;
  expect_packet_dispatches(controller, changed_controller, MULTI_CONTROLLER_MAGIC_GEN5, 3);

  SS_TOUCH_PACKET touch {};
  touch.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(touch, touch, SS_TOUCH_MAGIC, 1);
  auto changed_touch = touch;
  changed_touch.pointerId = 1;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 2);
  changed_touch = touch;
  changed_touch.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 3);
  changed_touch.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(touch, changed_touch, SS_TOUCH_MAGIC, 3);

  SS_PEN_PACKET pen {};
  pen.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(pen, pen, SS_PEN_MAGIC, 1);
  auto changed_pen = pen;
  changed_pen.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen = pen;
  changed_pen.penButtons = 1;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);
  changed_pen = pen;
  changed_pen.toolType = 1;
  expect_packet_dispatches(pen, changed_pen, SS_PEN_MAGIC, 3);

  SS_CONTROLLER_TOUCH_PACKET controller_touch {};
  controller_touch.eventType = LI_TOUCH_EVENT_MOVE;
  expect_packet_dispatches(controller_touch, controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 1);
  auto changed_controller_touch = controller_touch;
  changed_controller_touch.controllerNumber = 1;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 2);
  changed_controller_touch = controller_touch;
  changed_controller_touch.pointerId = 1;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 2);
  changed_controller_touch = controller_touch;
  changed_controller_touch.eventType = LI_TOUCH_EVENT_DOWN;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 3);
  changed_controller_touch.eventType = LI_TOUCH_EVENT_HOVER;
  expect_packet_dispatches(controller_touch, changed_controller_touch, SS_CONTROLLER_TOUCH_MAGIC, 3);

  SS_CONTROLLER_MOTION_PACKET motion {};
  expect_packet_dispatches(motion, motion, SS_CONTROLLER_MOTION_MAGIC, 1);
  auto changed_motion = motion;
  changed_motion.controllerNumber = 1;
  expect_packet_dispatches(motion, changed_motion, SS_CONTROLLER_MOTION_MAGIC, 2);
  changed_motion = motion;
  changed_motion.motionType = 1;
  expect_packet_dispatches(motion, changed_motion, SS_CONTROLLER_MOTION_MAGIC, 2);
}

namespace {
  /**
   * @brief Display that only carries geometry, for building a touch port.
   */
  class geometry_display_t: public platf::display_t {
  public:
    /**
     * @brief Report no frames; only the geometry is used.
     *
     * @return Always `capture_e::ok`.
     */
    platf::capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, const std::atomic<bool> *) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Allocate no image; only the geometry is used.
     *
     * @return Always `nullptr`.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return nullptr;
    }

    /**
     * @brief Leave the image untouched; only the geometry is used.
     *
     * @return Always 0.
     */
    int dummy_img(platf::img_t *) override {
      return 0;
    }
  };
}  // namespace

TEST(InputTouchPortTest, RebuildsTheTouchPortForARotatedDisplay) {
  // The display after turning from 90 to 270 degrees: same 3000x1920 native and 960x1500 logical size.
  geometry_display_t display;
  display.width = 3000;
  display.height = 1920;
  display.logical_width = 960;
  display.logical_height = 1500;
  display.env_width = 3000;
  display.env_height = 1920;
  display.env_logical_width = 960;
  display.env_logical_height = 1500;
  display.transform = 3;

  video::config_t config {};
  config.width = 3000;
  config.height = 1920;

  const auto port = video::make_port(&display, config);
  EXPECT_EQ(port.transform, 3);
  EXPECT_FLOAT_EQ(port.scalar_tpcoords, 2.0F);
}

TEST_F(InputSessionTest, TranslatesEditingKeysToCanonicalKeycodes) {
  config::input.keyboard = true;
  config::input.key_repeat_delay = std::chrono::milliseconds {0};

  std::vector<input::testing::keyboard_event_t> events;
  input::testing::set_keyboard_sink([&events](const input::testing::keyboard_event_t &event) {
    events.push_back(event);
  });

  auto mail = std::make_shared<safe::mail_raw_t>();
  auto session = input::alloc(mail, "editing-keys-client");
  ASSERT_NE(session, nullptr);

  constexpr std::uint8_t non_normalized = 0x01;  // SS_KBE_FLAG_NON_NORMALIZED

  struct editing_key_case {
    std::uint16_t client_key;  ///< Keycode sent by the client.
    std::uint16_t expected_key;  ///< Canonical keycode forwarded to the backend.
  };

  const std::array<editing_key_case, 8> cases {{
    {0x7A, 0x0100},  // SDL scancode Undo
    {0x7B, 0x0101},  // SDL scancode Cut
    {0x7C, 0x0102},  // SDL scancode Copy
    {0x7D, 0x0103},  // SDL scancode Paste
    {0x0100, 0x0100},  // Dedicated Undo
    {0x0101, 0x0101},  // Dedicated Cut
    {0x0102, 0x0102},  // Dedicated Copy
    {0x0103, 0x0103},  // Dedicated Paste
  }};

  for (const auto &editing_key : cases) {
    events.clear();
    input::testing::send_keyboard_packet(session, editing_key.client_key, 0, non_normalized, false);
    input::testing::send_keyboard_packet(session, editing_key.client_key, 0, non_normalized, true);
    ASSERT_EQ(events.size(), 2);
    EXPECT_EQ(events[0].key_code, editing_key.expected_key);
    EXPECT_FALSE(events[0].release);
    EXPECT_EQ(events[1].key_code, editing_key.expected_key);
    EXPECT_TRUE(events[1].release);
  }

  // Without the non-normalized flag, 0x7A-0x7D are the F11-F14 virtual keys and
  // must pass through untranslated.
  events.clear();
  input::testing::send_keyboard_packet(session, 0x7A, 0, 0, false);
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events[0].key_code, 0x7A);
  EXPECT_FALSE(events[0].release);
  input::testing::send_keyboard_packet(session, 0x7A, 0, 0, true);

  // A normalized F11-F14 keycode (0x807A-0x807D) that also carries the
  // non-normalized flag must remain a function key and not be aliased to an
  // editing key. Only the low byte reaches the backend after prefix stripping.
  const std::array<std::uint16_t, 4> normalized_function_keys {0x807A, 0x807B, 0x807C, 0x807D};
  for (const auto normalized_key : normalized_function_keys) {
    events.clear();
    input::testing::send_keyboard_packet(session, normalized_key, 0, non_normalized, false);
    ASSERT_EQ(events.size(), 1);
    EXPECT_EQ(events[0].key_code, normalized_key & 0x00FF);
    EXPECT_FALSE(events[0].release);
    input::testing::send_keyboard_packet(session, normalized_key, 0, non_normalized, true);
  }
  input::testing::set_keyboard_sink({});
}

#ifdef _WIN32
namespace {
  /**
   * @brief What the fake libvirtualgamepad driver has been asked to do, shared with the test.
   */
  struct fake_vgamepad_state_t {
    std::mutex mutex;  ///< Guards every field; the backend's feedback thread polls concurrently.
    std::map<std::uint32_t, lvg::profile> controllers;  ///< Live controllers by slot.
    std::map<std::uint32_t, lvg::input_state_request> inputs;  ///< Last input report by slot.
    std::map<std::uint32_t, std::deque<lvg::feedback_event>> feedback;  ///< Pending feedback events by slot.
    std::vector<lvg::touch_state_request> touches;  ///< Every touch report, in order.
    int busy_creates = 0;  ///< Create calls left that report ERROR_BUSY, as while PnP removes a device.
    int failed_creates = 0;  ///< Create calls left that report ERROR_NOT_SUPPORTED.
    bool dead = false;  ///< The control device went away: every call fails until a new connection opens.
    int connects = 0;  ///< Connections opened so far.
    bool refuse_connects = false;  ///< The driver is gone: connect() fails.
    int not_ready_submits = 0;  ///< Input submits left that report ERROR_NOT_READY (one controller, not the device).

    /**
     * @brief Number of connections opened.
     *
     * @return Connection count.
     */
    int connect_count() {
      std::lock_guard lock {mutex};
      return connects;
    }

    /**
     * @brief Number of live controllers.
     *
     * @return Controller count.
     */
    std::size_t controller_count() {
      std::lock_guard lock {mutex};
      return controllers.size();
    }

    /**
     * @brief Last input report submitted for a slot.
     *
     * @param slot Driver slot.
     * @return Input report, zeroed when none was submitted.
     */
    lvg::input_state_request input(const int slot) {
      std::lock_guard lock {mutex};
      return inputs[static_cast<std::uint32_t>(slot)];
    }

    /**
     * @brief Queue a PlayStation output report (rumble only) as feedback from the host.
     *
     * @param slot Driver slot.
     * @param low Low-frequency motor.
     * @param high High-frequency motor.
     */
    void push_rumble(const int slot, const std::uint16_t low, const std::uint16_t high) {
      lvg::playstation_output_feedback payload {};
      payload.low_frequency = low;
      payload.high_frequency = high;
      lvg::feedback_event event {};
      event.type = lvg::feedback_type::playstation_output;
      event.payload_size = sizeof(payload);
      std::memcpy(event.payload, &payload, sizeof(payload));
      std::lock_guard lock {mutex};
      feedback[static_cast<std::uint32_t>(slot)].push_back(event);
    }
  };

  /**
   * @brief In-memory stand-in for the libvirtualgamepad driver.
   */
  class fake_vgamepad_driver_t final: public platf::vgamepad::driver_t {
  public:
    /**
     * @brief Record into shared state.
     *
     * @param state State the test inspects.
     */
    explicit fake_vgamepad_driver_t(std::shared_ptr<fake_vgamepad_state_t> state):
        state {std::move(state)} {}

    /**
     * @brief Closing the handle releases every controller it created, as the real driver does.
     */
    ~fake_vgamepad_driver_t() override {
      if (connected) {
        std::lock_guard lock {state->mutex};
        state->controllers.clear();
        state->inputs.clear();
      }
    }

    DWORD connect() override {
      std::lock_guard lock {state->mutex};
      if (state->refuse_connects) {
        return ERROR_FILE_NOT_FOUND;
      }
      ++state->connects;
      state->dead = false;  // A new connection reaches the restarted driver.
      connected = true;
      return ERROR_SUCCESS;
    }

    lvg::profile_mask_t available_profiles() const override {
      return lvg::profile_bit(lvg::profile::xbox_one) | lvg::profile_bit(lvg::profile::xbox_series) |
             lvg::profile_bit(lvg::profile::dualshock_4) | lvg::profile_bit(lvg::profile::dualsense) |
             lvg::profile_bit(lvg::profile::switch_pro) | lvg::profile_bit(lvg::profile::steam_controller);
    }

    std::uint32_t maximum_controllers() const override {
      return 16;
    }

    DWORD create_controller(const std::uint32_t controller_id, const lvg::profile profile) override {
      std::lock_guard lock {state->mutex};
      if (state->dead) {
        return ERROR_INVALID_HANDLE;
      }
      if (state->failed_creates > 0) {
        --state->failed_creates;
        return ERROR_NOT_SUPPORTED;
      }
      if (state->busy_creates > 0) {
        --state->busy_creates;
        return ERROR_BUSY;
      }
      state->controllers[controller_id] = profile;
      return ERROR_SUCCESS;
    }

    DWORD destroy_controller(const std::uint32_t controller_id) override {
      std::lock_guard lock {state->mutex};
      if (state->dead) {
        return ERROR_INVALID_HANDLE;
      }
      state->inputs.erase(controller_id);
      state->feedback.erase(controller_id);
      return state->controllers.erase(controller_id) ? ERROR_SUCCESS : ERROR_NOT_FOUND;
    }

    DWORD submit_input_state(const lvg::input_state_request &input) override {
      std::lock_guard lock {state->mutex};
      if (state->dead) {
        return ERROR_INVALID_HANDLE;
      }
      if (state->not_ready_submits > 0) {
        --state->not_ready_submits;
        return ERROR_NOT_READY;
      }
      if (!state->controllers.contains(input.controller_id)) {
        return ERROR_NOT_FOUND;
      }
      state->inputs[input.controller_id] = input;
      return ERROR_SUCCESS;
    }

    DWORD submit_touch_state(const lvg::touch_state_request &input) override {
      std::lock_guard lock {state->mutex};
      state->touches.push_back(input);
      return ERROR_SUCCESS;
    }

    DWORD submit_motion_state(const lvg::motion_state_request & /*input*/) override {
      return ERROR_SUCCESS;
    }

    DWORD submit_battery_state(const lvg::battery_state_request & /*input*/) override {
      return ERROR_SUCCESS;
    }

    DWORD poll_feedback(const std::uint32_t controller_id, lvg::feedback_event *event) override {
      std::lock_guard lock {state->mutex};
      if (state->dead) {
        return ERROR_INVALID_HANDLE;
      }
      auto &pending = state->feedback[controller_id];
      if (pending.empty()) {
        return ERROR_NO_MORE_ITEMS;
      }
      *event = pending.front();
      pending.pop_front();
      return ERROR_SUCCESS;
    }

  private:
    std::shared_ptr<fake_vgamepad_state_t> state;  ///< Shared with the test.
    bool connected = false;  ///< Whether connect() succeeded on this instance.
  };

  /**
   * @brief Fixture that routes gamepads to a fake libvirtualgamepad driver.
   */
  class InputVgamepadSessionTest: public ::testing::Test {
  protected:
    /**
     * @brief Install the fake driver and a platform backend that uses it.
     */
    void SetUp() override {
      original_input_ = config::input;
      config::input.controller = true;
      config::input.gamepad = "xseries";
      config::input.gamepad_driver = config::GAMEPAD_DRIVER_VGAMEPAD;
      platf::vgamepad::testing::set_driver_factory([state = state_]() {
        return std::make_unique<fake_vgamepad_driver_t>(state);
      });

      auto platform_input = platf::input();
      ASSERT_TRUE(platform_input);
      input::testing::set_platform_input(std::move(platform_input));
    }

    /**
     * @brief Destroy retained sessions, restore the real driver and the configuration.
     */
    void TearDown() override {
      input::testing::set_input_packet_hook({});
      input::testing::set_input_task_sink({});
      input::terminate_gamepads();
      input::testing::set_platform_input({});
      platf::vgamepad::testing::set_driver_factory({});
      config::input = std::move(original_input_);
    }

    /**
     * @brief Fake driver state for the current test.
     *
     * @return Shared state.
     */
    fake_vgamepad_state_t &driver() const {
      return *state_;
    }

  private:
    std::shared_ptr<fake_vgamepad_state_t> state_ = std::make_shared<fake_vgamepad_state_t>();  ///< Fake driver state.
    config::input_t original_input_;  ///< Input configuration restored after each test.
  };

  /**
   * @brief Wait briefly for a feedback message from the backend's poll thread.
   *
   * @param queue Feedback queue of the stream.
   * @return The message, or no value after the timeout.
   */
  std::optional<platf::gamepad_feedback_msg_t> pop_feedback(const platf::feedback_queue_t &queue) {
    if (auto message = queue->pop(std::chrono::milliseconds {500})) {
      return *message;
    }
    return std::nullopt;
  }
}  // namespace

TEST_F(InputVgamepadSessionTest, ConvertsConfiguredGuideComboOnlyWhileAllButtonsArePressed) {
  config::input.back_button_timeout = std::chrono::milliseconds {-1};
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "guide-chord");
  ASSERT_NE(stream_input, nullptr);
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);

  const auto send_buttons = [&](std::uint32_t buttons, std::uint8_t left_trigger = 0, std::uint8_t right_trigger = 0) {
    NV_MULTI_CONTROLLER_PACKET packet {};
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little(MULTI_CONTROLLER_MAGIC_GEN5);
    packet.controllerNumber = 0;
    packet.activeGamepadMask = 1;
    packet.buttonFlags = static_cast<std::uint16_t>(buttons);
    packet.buttonFlags2 = static_cast<std::uint16_t>(buttons >> 16);
    packet.leftTrigger = left_trigger;
    packet.rightTrigger = right_trigger;
    std::vector<std::uint8_t> bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    input::passthrough(stream_input, std::move(bytes));
    input::testing::process_queued_messages(stream_input);
    return driver().input(id);
  };
  const auto has = [](const lvg::input_state_request &input, std::uint32_t button) {
    return (input.buttons & button) != 0;
  };

  constexpr auto chord = platf::X | platf::Y | platf::LEFT_BUTTON | platf::RIGHT_BUTTON;
  const auto disabled = send_buttons(chord);
  EXPECT_FALSE(has(disabled, platf::HOME));
  EXPECT_TRUE(has(disabled, platf::X));

  config::input.guide_button_combo = chord;
  const auto partial = send_buttons(chord & ~platf::Y);
  EXPECT_FALSE(has(partial, platf::HOME));
  EXPECT_TRUE(has(partial, platf::X));
  EXPECT_TRUE(has(partial, platf::LEFT_BUTTON));

  const auto pressed = send_buttons(chord | platf::A | platf::DPAD_UP);
  EXPECT_TRUE(has(pressed, platf::HOME));
  EXPECT_TRUE(has(pressed, platf::A));
  EXPECT_TRUE(has(pressed, platf::DPAD_UP));
  for (const auto button : {platf::X, platf::Y, platf::LEFT_BUTTON, platf::RIGHT_BUTTON}) {
    EXPECT_FALSE(has(pressed, button));
  }

  EXPECT_TRUE(has(send_buttons(chord | platf::A), platf::HOME));
  const auto partly_released = send_buttons(platf::X | platf::LEFT_BUTTON | platf::A);
  EXPECT_FALSE(has(partly_released, platf::HOME));
  EXPECT_TRUE(has(partly_released, platf::X));
  EXPECT_TRUE(has(partly_released, platf::LEFT_BUTTON));

  const auto released = send_buttons(platf::A | platf::DPAD_DOWN);
  EXPECT_FALSE(has(released, platf::HOME));
  EXPECT_TRUE(has(released, platf::A));
  EXPECT_TRUE(has(released, platf::DPAD_DOWN));
  const auto separate_button = send_buttons(platf::X);
  EXPECT_TRUE(has(separate_button, platf::X));
  EXPECT_FALSE(has(separate_button, platf::HOME));

  EXPECT_TRUE(has(send_buttons(chord), platf::HOME));
  EXPECT_FALSE(has(send_buttons(0), platf::HOME));

  config::input.guide_button_combo = platf::A | config::GUIDE_COMBO_L2 | config::GUIDE_COMBO_R2;
  EXPECT_FALSE(has(send_buttons(platf::A, 127, 255), platf::HOME));
  EXPECT_FALSE(has(send_buttons(platf::A, 255, 127), platf::HOME));
  const auto trigger_chord = send_buttons(platf::A, 128, 255);
  EXPECT_TRUE(has(trigger_chord, platf::HOME));
  EXPECT_FALSE(has(trigger_chord, platf::A));
  EXPECT_EQ(trigger_chord.left_trigger, 0);
  EXPECT_EQ(trigger_chord.right_trigger, 0);
  const auto trigger_released = send_buttons(platf::A, 127, 255);
  EXPECT_FALSE(has(trigger_released, platf::HOME));
  EXPECT_TRUE(has(trigger_released, platf::A));
  EXPECT_GT(trigger_released.left_trigger, 0);
}

TEST_F(InputVgamepadSessionTest, ReusesGamepadsAcrossPauseAndDestroysThemOnTermination) {
  const std::string session_id = "paired-client-certificate";
  auto first = input::alloc(std::make_shared<safe::mail_raw_t>(), session_id);
  ASSERT_NE(first, nullptr);

  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto original_id = input::testing::alloc_gamepad(first, 0, metadata);
  ASSERT_GE(original_id, 0);
  EXPECT_EQ(driver().controller_count(), 1u);

  const std::weak_ptr<input::input_t> paused = first;
  first.reset();
  EXPECT_FALSE(paused.expired());
  EXPECT_EQ(driver().controller_count(), 1u);

  auto resumed = input::alloc(std::make_shared<safe::mail_raw_t>(), session_id);
  ASSERT_NE(resumed, nullptr);
  EXPECT_EQ(paused.lock(), resumed);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), original_id);
  EXPECT_EQ(driver().controller_count(), 1u);

  input::terminate_gamepads(session_id);
  EXPECT_EQ(input::testing::gamepad_id(resumed, 0), -1);
  EXPECT_EQ(driver().controller_count(), 0u);

  auto replacement = input::alloc(std::make_shared<safe::mail_raw_t>(), session_id);
  EXPECT_NE(replacement, resumed);
}

TEST_F(InputVgamepadSessionTest, ReplaysMotionAndRumbleAfterResumedControllerArrival) {
  config::input.gamepad = "ds5";
  const std::string session_id = "late-controller-arrival";
  const auto capabilities = static_cast<std::uint16_t>(LI_CCAP_ACCEL | LI_CCAP_GYRO | LI_CCAP_RUMBLE);
  auto first_mail = std::make_shared<safe::mail_raw_t>();
  auto stream_input = input::alloc(first_mail, session_id);
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_PS, capabilities, 0});
  ASSERT_GE(id, 0);
  auto old_queue = first_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
  while (old_queue->pop(std::chrono::milliseconds {0})) {
    // Discard initial motion requests before simulating a reconnect.
  }

  const auto expect_motion_requests = [](const platf::feedback_queue_t &queue) {
    for (const auto motion_type : {LI_MOTION_TYPE_ACCEL, LI_MOTION_TYPE_GYRO}) {
      const auto request = queue->pop(std::chrono::milliseconds {0});
      ASSERT_TRUE(request);
      EXPECT_EQ(request->type, platf::gamepad_feedback_e::set_motion_event_state);
      EXPECT_EQ(request->id, 0);
      EXPECT_EQ(request->data.motion_event_state.motion_type, motion_type);
      EXPECT_EQ(request->data.motion_event_state.report_rate, 100);
    }
  };

  for (int reconnect = 0; reconnect < 3; ++reconnect) {
    auto resumed_mail = std::make_shared<safe::mail_raw_t>();
    auto resumed = input::alloc(resumed_mail, session_id);
    ASSERT_EQ(resumed, stream_input);
    auto feedback = resumed_mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);
    // Model the client discarding requests received before controller assignment.
    expect_motion_requests(feedback);
    ASSERT_FALSE(feedback->pop(std::chrono::milliseconds {0}));
    driver().push_rumble(id, 1234, 5678);
    ASSERT_TRUE(pop_feedback(feedback));

    SS_CONTROLLER_ARRIVAL_PACKET arrival {};
    arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
    arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
    arrival.controllerNumber = 0;
    arrival.type = LI_CTYPE_PS;
    arrival.capabilities = util::endian::little(capabilities);
    std::vector<std::uint8_t> bytes(sizeof(arrival));
    std::memcpy(bytes.data(), &arrival, sizeof(arrival));
    input::passthrough(resumed, std::move(bytes));
    input::testing::process_queued_messages(resumed);

    expect_motion_requests(feedback);
    // Identical feedback sent before client readiness must not suppress this rumble.
    driver().push_rumble(id, 1234, 5678);
    const auto rumble = pop_feedback(feedback);
    ASSERT_TRUE(rumble);
    EXPECT_EQ(rumble->type, platf::gamepad_feedback_e::rumble);
    EXPECT_EQ(rumble->data.rumble.lowfreq, 1234);
    EXPECT_EQ(rumble->data.rumble.highfreq, 5678);
    EXPECT_FALSE(old_queue->pop(std::chrono::milliseconds {0}));
    EXPECT_EQ(input::testing::gamepad_id(resumed, 0), id);
    EXPECT_EQ(driver().controller_count(), 1u);
    old_queue = std::move(feedback);
  }
}

TEST_F(InputVgamepadSessionTest, ReportsMissingRetainedBackendOnArrival) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "missing-retained-backend");
  const platf::gamepad_arrival_t metadata {LI_CTYPE_XBOX, 0, 0};
  const auto id = input::testing::alloc_gamepad(stream_input, 0, metadata);
  ASSERT_GE(id, 0);
  platf::free_gamepad(input::testing::platform_input(), id);
  EXPECT_EQ(input::testing::alloc_gamepad(stream_input, 0, metadata), -1);
}

TEST_F(InputVgamepadSessionTest, CreatesTheProfileTheClientReports) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "client-type");
  config::input.gamepad = "auto";
  const auto ps = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_PS, LI_CCAP_GYRO, 0});
  const auto nintendo = input::testing::alloc_gamepad(stream_input, 1, {LI_CTYPE_NINTENDO, 0, 0});
  ASSERT_GE(ps, 0);
  ASSERT_GE(nintendo, 0);
  std::lock_guard lock {driver().mutex};
  EXPECT_EQ(driver().controllers.at(static_cast<std::uint32_t>(ps)), lvg::profile::dualsense);
  EXPECT_EQ(driver().controllers.at(static_cast<std::uint32_t>(nintendo)), lvg::profile::switch_pro);
}

/**
 * @brief A negotiated arrival creates one controller of the reported model, and clearing unused slots leaves it alone.
 */
TEST_F(InputVgamepadSessionTest, AllocatesOnlyTheNegotiatedController) {
  config::input.gamepad = "auto";
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "negotiated-controller");
  input::testing::set_input_task_sink([](auto) {
  });

  SS_CONTROLLER_ARRIVAL_PACKET arrival {};
  arrival.header.size = util::endian::big<std::uint32_t>(sizeof(arrival) - sizeof(arrival.header.size));
  arrival.header.magic = util::endian::little(SS_CONTROLLER_ARRIVAL_MAGIC);
  arrival.type = 0x21;  // Xbox family, Xbox One model in the high nibble
  std::vector<std::uint8_t> arrival_bytes(sizeof(arrival));
  std::memcpy(arrival_bytes.data(), &arrival, sizeof(arrival));
  input::passthrough(stream_input, std::move(arrival_bytes));
  input::testing::process_queued_messages(stream_input);

  const auto id = input::testing::gamepad_id(stream_input, 0);
  ASSERT_GE(id, 0);
  {
    std::lock_guard lock {driver().mutex};
    ASSERT_EQ(driver().controllers.size(), 1u);
    EXPECT_EQ(driver().controllers.at(static_cast<std::uint32_t>(id)), lvg::profile::xbox_one);
  }

  NV_MULTI_CONTROLLER_PACKET inactive {};
  inactive.header.size = util::endian::big<std::uint32_t>(sizeof(inactive) - sizeof(inactive.header.size));
  inactive.header.magic = util::endian::little(MULTI_CONTROLLER_MAGIC_GEN5);
  inactive.activeGamepadMask = util::endian::little<std::uint16_t>(1);
  for (int slot = 1; slot < 4; ++slot) {
    inactive.controllerNumber = util::endian::little<std::int16_t>(slot);
    std::vector<std::uint8_t> inactive_bytes(sizeof(inactive));
    std::memcpy(inactive_bytes.data(), &inactive, sizeof(inactive));
    input::passthrough(stream_input, std::move(inactive_bytes));
  }
  input::testing::process_queued_messages(stream_input);

  EXPECT_EQ(input::testing::gamepad_id(stream_input, 0), id);
  std::lock_guard lock {driver().mutex};
  EXPECT_EQ(driver().controllers.size(), 1u);
}

/**
 * @brief The disconnect reset releases every held mouse button, including X2.
 */
TEST_F(InputVgamepadSessionTest, ReleasesEveryHeldMouseButtonOnDisconnect) {
  std::vector<INPUT> sent;
  platf::tests::set_send_input_hook([&sent](const INPUT &event) {
    sent.push_back(event);
  });
  auto restore = util::fail_guard([] {
    platf::tests::set_send_input_hook({});
  });
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "held-mouse-buttons");
  ASSERT_NE(stream_input, nullptr);

  struct expected_t {
    std::uint8_t button;  ///< Moonlight button ID.
    DWORD down;  ///< SendInput flags for the press.
    DWORD up;  ///< SendInput flags for the release.
    DWORD data;  ///< X button number, or zero.
  };

  const std::array<expected_t, 5> buttons {{
    {BUTTON_LEFT, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0},
    {BUTTON_MIDDLE, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0},
    {BUTTON_RIGHT, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0},
    {BUTTON_X1, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1},
    {BUTTON_X2, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2},
  }};

  for (const auto &expected : buttons) {
    SCOPED_TRACE(static_cast<int>(expected.button));
    sent.clear();
    input::testing::send_mouse_button_packet(stream_input, expected.button, false);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.back().type, INPUT_MOUSE);
    EXPECT_EQ(sent.back().mi.dwFlags, expected.down);
    EXPECT_EQ(sent.back().mi.mouseData, expected.data);

    // A disconnect must release the button even though the client never sent the release.
    sent.clear();
    input::testing::release_held_mouse_buttons();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.back().mi.dwFlags, expected.up);
    EXPECT_EQ(sent.back().mi.mouseData, expected.data);
  }
}

TEST_F(InputVgamepadSessionTest, FinishesABusyCreationOnTheWorkerInsteadOfBlockingInput) {
  {
    std::lock_guard lock {driver().mutex};
    driver().busy_creates = 3;
  }
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "busy-slot");
  const auto started = std::chrono::steady_clock::now();
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);
  EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds {100});

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
  while (driver().controller_count() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  EXPECT_EQ(driver().controller_count(), 1u);
}

TEST_F(InputVgamepadSessionTest, LetsOnlyTheFirstFingerDriveASteamControllerPad) {
  config::input.gamepad = "auto";
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "steam-touch");
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_STEAM, LI_CCAP_TOUCHPAD, 0});
  ASSERT_GE(id, 0);

  const auto touch = [&](std::uint8_t event, std::uint32_t pointer, float x) {
    platf::gamepad_touch(input::testing::platform_input(), {{id, 0}, event, pointer, x, 0.5F, 1.0F});
  };
  touch(LI_TOUCH_EVENT_DOWN, 1, 0.10F);  // left pad down
  touch(LI_TOUCH_EVENT_DOWN, 2, 0.20F);  // second finger on the left pad: held, not driving
  touch(LI_TOUCH_EVENT_MOVE, 2, 0.30F);
  touch(LI_TOUCH_EVENT_MOVE, 1, 0.15F);
  touch(LI_TOUCH_EVENT_UP, 1, 0.15F);  // pad stays down; finger 2 takes over
  touch(LI_TOUCH_EVENT_MOVE, 2, 0.35F);
  touch(LI_TOUCH_EVENT_UP, 2, 0.35F);

  std::lock_guard lock {driver().mutex};
  const auto &touches = driver().touches;
  ASSERT_EQ(touches.size(), 4u);
  EXPECT_EQ(touches[0].event_type, static_cast<std::uint8_t>(lvg::touch_event::down));
  EXPECT_EQ(touches[1].event_type, static_cast<std::uint8_t>(lvg::touch_event::move));
  EXPECT_EQ(touches[1].x, platf::vgamepad::to_normalized_touch(0.30F));
  EXPECT_EQ(touches[2].event_type, static_cast<std::uint8_t>(lvg::touch_event::move));
  EXPECT_EQ(touches[2].x, platf::vgamepad::to_normalized_touch(0.70F));
  EXPECT_EQ(touches[3].event_type, static_cast<std::uint8_t>(lvg::touch_event::up));
  for (const auto &report : touches) {
    EXPECT_EQ(report.contact_index, 0);
  }
}

TEST_F(InputVgamepadSessionTest, ReportsTheDriverAvailableWhileItsExclusiveConnectionIsOpen) {
  // The fixture's backend holds the connection; a second probe must not be needed.
  platf::vgamepad::testing::set_driver_factory([]() -> std::unique_ptr<platf::vgamepad::driver_t> {
    return nullptr;
  });
  EXPECT_TRUE(platf::vgamepad::driver_available());
}

TEST_F(InputVgamepadSessionTest, ReconnectsAndRecreatesPadsWhenTheDriverRestarts) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "driver-restart");
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);
  ASSERT_EQ(driver().connect_count(), 1);
  {
    std::lock_guard lock {driver().mutex};
    driver().dead = true;
  }

  platf::gamepad_update(input::testing::platform_input(), id, {platf::A, 0, 0, 0, 0, 0, 0});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
  while ((driver().connect_count() < 2 || driver().controller_count() == 0) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  EXPECT_EQ(driver().connect_count(), 2);
  EXPECT_EQ(driver().controller_count(), 1u);
  EXPECT_EQ(driver().input(id).buttons, platf::A);  // the last state is replayed on the new controller
}

TEST_F(InputVgamepadSessionTest, ReconnectsWhenAControllerArrivesAfterTheDriverRestarted) {
  {
    std::lock_guard lock {driver().mutex};
    driver().dead = true;
  }
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "restart-while-idle");
  EXPECT_GE(input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0}), 0);
  EXPECT_EQ(driver().connect_count(), 2);
  EXPECT_EQ(driver().controller_count(), 1u);
}

TEST_F(InputVgamepadSessionTest, DoesNotReconnectForAnOrdinaryCreateFailure) {
  {
    std::lock_guard lock {driver().mutex};
    driver().failed_creates = 1;
  }
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "unsupported");
  EXPECT_EQ(input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0}), -1);
  EXPECT_EQ(driver().connect_count(), 1);
}

TEST_F(InputVgamepadSessionTest, RecreatesOnlyTheAffectedPadWhenOneControllerIsNotReady) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "not-ready");
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);
  {
    std::lock_guard lock {driver().mutex};
    driver().not_ready_submits = 1;
  }
  platf::gamepad_update(input::testing::platform_input(), id, {platf::B, 0, 0, 0, 0, 0, 0});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {2};
  while (driver().input(id).buttons != platf::B && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  EXPECT_EQ(driver().input(id).buttons, platf::B);  // recreated and replayed on the same connection
  EXPECT_EQ(driver().connect_count(), 1);
}

TEST_F(InputVgamepadSessionTest, ReportsTheDriverUnavailableOnlyWhileItCannotBeReopened) {
  auto stream_input = input::alloc(std::make_shared<safe::mail_raw_t>(), "driver-gone");
  const auto id = input::testing::alloc_gamepad(stream_input, 0, {LI_CTYPE_XBOX, 0, 0});
  ASSERT_GE(id, 0);
  EXPECT_TRUE(platf::vgamepad::driver_available());
  {
    std::lock_guard lock {driver().mutex};
    driver().dead = true;
    driver().refuse_connects = true;
  }
  platf::gamepad_update(input::testing::platform_input(), id, {platf::A, 0, 0, 0, 0, 0, 0});
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {3};
  while (platf::vgamepad::driver_available() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds {5});
  }
  EXPECT_FALSE(platf::vgamepad::driver_available());

  {
    std::lock_guard lock {driver().mutex};
    driver().refuse_connects = false;
  }
  deadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
  while ((!platf::vgamepad::driver_available() || driver().controller_count() == 0) && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds {10});
  }
  EXPECT_TRUE(platf::vgamepad::driver_available());
  EXPECT_EQ(driver().controller_count(), 1u);
}
#endif
