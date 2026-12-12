/**
 * @file tests/software_encode_test_utils.h
 * @brief Helpers shared by tests that run the production software encode path on CPU frames.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

// lib includes
#include <lizardbyte/common/env.h>

#ifdef _WIN32
  // lib includes
  #include <boost/process/v1/windows.hpp>
#endif

// local includes
#include <src/compat/boost_process.h>
#include <src/platform/common.h>
#include <src/utility.h>
#include <src/video.h>

namespace video {
  /**
   * @brief Create the production conversion device without starting desktop capture.
   * @param display Deterministic display supplying CPU frames.
   * @param encoder Backend under test.
   * @param config Negotiated client configuration.
   * @return Production encode device.
   */
  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &display, const encoder_t &encoder, const config_t &config);

  /**
   * @brief Create a production encoding session for deterministic test frames.
   * @param display Display geometry and codec support.
   * @param encoder Backend under test.
   * @param config Negotiated client configuration.
   * @param width Capture width.
   * @param height Capture height.
   * @param device Frame conversion device.
   * @return Production encode session.
   */
  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *display, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> device);

  /**
   * @brief Encode and queue a frame using the same path as a streaming session.
   * @param frame_nr Monotonic frame number.
   * @param session Production encode session.
   * @param packets Encoded packet queue.
   * @param channel_data Unused stream identity for this headless test.
   * @param frame_timestamp Optional capture timestamp.
   * @return Zero on successful encoding.
   */
  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp);
}  // namespace video

namespace test_utils::software_encode {
  /**
   * @brief CPU display exercising production color conversion without a desktop or GPU.
   */
  class cpu_display_t: public platf::display_t {
  public:
    /**
     * @brief Set a small frame size accepted by every software codec, including the legacy ones.
     */
    cpu_display_t() {
      width = 176;
      height = 144;
      env_width = width;
      env_height = height;
    }

    /**
     * @brief Keep desktop capture disabled; frames are supplied directly by the test.
     * @param push Unused capture callback.
     * @param pull Unused image allocation callback.
     * @param cursor Unused cursor state.
     * @return Successful capture shutdown.
     */
    platf::capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, const std::atomic<bool> *cursor) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Leave image allocation to the deterministic test buffer.
     * @return Empty image handle.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return {};
    }

    /**
     * @brief Accept the caller's initialized image.
     * @param image Unused image.
     * @return Zero on success.
     */
    int dummy_img(platf::img_t *image) override {
      return 0;
    }

    /**
     * @brief Request production software color conversion.
     * @param format Requested encoder pixel format.
     * @return CPU encode device wrapped by the production software converter.
     */
    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e format) override {
      return std::make_unique<platf::avcodec_encode_device_t>();
    }
  };

  /**
   * @brief Stream configuration for a small, single-slice software encode at 30 fps and 1000 kbps.
   *
   * @param video_format Sunshine video format to encode.
   * @return Configuration matching `cpu_display_t`.
   */
  inline video::config_t small_stream_config(int video_format) {
    video::config_t config {};
    config.videoFormat = video_format;
    config.width = 176;
    config.height = 144;
    config.framerate = 30;
    config.framerateX100 = 3000;
    config.bitrate = 1000;
    config.slicesPerFrame = 1;
    config.numRefFrames = 1;
    config.encoderCscMode = 1;
    return config;
  }

  /**
   * @brief Create a production software encode session for a CPU display.
   *
   * @param display Display supplying the frame geometry.
   * @param config Negotiated client configuration.
   * @return Encode session, or null on failure.
   */
  inline std::unique_ptr<video::encode_session_t> make_software_session(cpu_display_t &display, const video::config_t &config) {
    auto device = video::make_encode_device(display, video::software, config);
    if (!device) {
      return nullptr;
    }
    return video::make_encode_session(&display, video::software, config, display.width, display.height, std::move(device));
  }

  /**
   * @brief BGRA frame owning its pixels, ready to pass to an encode session's `convert`.
   */
  class bgra_frame_t {
  public:
    /**
     * @brief Allocate a uniformly filled frame.
     * @param width Frame width in pixels.
     * @param height Frame height in pixels.
     * @param fill Value of every byte.
     */
    bgra_frame_t(int width, int height, std::uint8_t fill):
        pixels(static_cast<std::size_t>(width) * height * 4, fill) {
      image.data = pixels.data();
      image.width = width;
      image.height = height;
      image.pixel_pitch = 4;
      image.row_pitch = width * image.pixel_pitch;
    }

    /**
     * @brief Not copyable, because `image` points into `pixels`.
     */
    bgra_frame_t(const bgra_frame_t &) = delete;

    /**
     * @brief Not copyable, because `image` points into `pixels`.
     * @return Never returns.
     */
    bgra_frame_t &operator=(const bgra_frame_t &) = delete;

    std::vector<std::uint8_t> pixels;  ///< BGRA pixel bytes.
    platf::img_t image;  ///< Image view over `pixels`.
  };

  /**
   * @brief Encode one test frame: the first frame is requested as IDR, the others as inter frames.
   *
   * The first pixel changes with the frame number so consecutive frames differ.
   *
   * @param session Production encode session.
   * @param frame Frame to encode.
   * @param frame_nr Monotonic frame number, starting at 0.
   * @param packets Queue receiving the encoded packets.
   * @return Zero on success.
   */
  inline int encode_test_frame(video::encode_session_t &session, bgra_frame_t &frame, int frame_nr, safe::mail_raw_t::queue_t<video::packet_t> &packets) {
    frame.pixels[0] = static_cast<std::uint8_t>(frame_nr * 20);
    if (auto status = session.convert(frame.image)) {
      return status;
    }
    if (frame_nr == 0) {
      session.request_idr_frame();
    } else {
      session.request_normal_frame();
    }
    return video::encode(frame_nr, session, packets, nullptr, std::nullopt);
  }

  /**
   * @brief Frames reported by an external FFmpeg decoder.
   */
  struct decoded_stream_t {
    int exit_code = -1;  ///< FFmpeg exit status, or -1 when it could not run.
    std::size_t frames = 0;  ///< Number of decoded frames.
    std::string log;  ///< Complete FFmpeg log, for failure messages.
  };

  /**
   * @brief Find the FFmpeg executable that decodes test streams.
   *
   * Sunshine links an encoder-only FFmpeg, so tests decode in a separate FFmpeg process. The
   * `SUNSHINE_TEST_FFMPEG_EXECUTABLE` environment variable replaces the path configured at build time.
   *
   * @return FFmpeg executable, empty when none is configured.
   */
  inline std::filesystem::path test_ffmpeg_executable() {
    if (auto override_path = lizardbyte::common::get_env("SUNSHINE_TEST_FFMPEG_EXECUTABLE"); !override_path.empty()) {
      return override_path;
    }
    return SUNSHINE_TEST_FFMPEG_EXECUTABLE;
  }

  /**
   * @brief Decode a raw elementary stream in a separate FFmpeg process and count its frames.
   *
   * The `showinfo` filter logs one line per decoded frame.
   *
   * @param ffmpeg FFmpeg executable.
   * @param stream Raw elementary stream to decode.
   * @param demuxer FFmpeg demuxer for the stream, such as `mpegvideo`.
   * @param log_path File that receives FFmpeg's log.
   * @return Exit status, decoded frame count, and the complete log.
   */
  inline decoded_stream_t decode_with_ffmpeg(const std::filesystem::path &ffmpeg, const std::filesystem::path &stream, const std::string &demuxer, const std::filesystem::path &log_path) {
    namespace bp = boost::process::v1;

    decoded_stream_t result;
    std::error_code ec;
    bp::child child(
      ffmpeg.string(),
      bp::args({"-hide_banner", "-nostdin", "-nostats", "-loglevel", "info", "-f", demuxer, "-i", stream.string(), "-vf", "showinfo", "-f", "null", "-"}),
      bp::std_out > bp::null,
      bp::std_err > log_path.string(),
#ifdef _WIN32
      bp::windows::create_no_window,
#endif
      ec
    );
    if (ec) {
      result.log = "Could not start FFmpeg: " + ec.message();
      return result;
    }
    child.wait(ec);
    result.exit_code = ec ? -1 : child.exit_code();

    std::ifstream log_file(log_path);
    std::stringstream log;
    log << log_file.rdbuf();
    result.log = log.str();

    const std::regex frame_line(R"(\] n: *[0-9]+ )");
    std::istringstream lines(result.log);
    for (std::string line; std::getline(lines, line);) {
      if (std::regex_search(line, frame_line)) {
        ++result.frames;
      }
    }
    return result;
  }
}  // namespace test_utils::software_encode
