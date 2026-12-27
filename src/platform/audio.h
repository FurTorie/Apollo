/**
 * @file src/platform/audio.h
 * @brief Audio device boundary, independent of video and host services.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace platf {
  struct sink_t {
    // Play on host PC
    std::string host;

    // On macOS and Windows, it is not possible to create a virtual sink
    // Therefore, it is optional
    struct null_t {
      std::string stereo;
      std::string surround51;
      std::string surround71;
    };

    std::optional<null_t> null;
  };

  enum class capture_e : int {
    ok,  ///< Success
    reinit,  ///< Need to reinitialize
    timeout,  ///< Timeout
    interrupted,  ///< Capture was interrupted
    error  ///< Error
  };

  class mic_t {
  public:
    virtual capture_e sample(std::vector<float> &frame_buffer) = 0;

    virtual ~mic_t() = default;
  };

  class audio_control_t {
  public:
    virtual int set_sink(const std::string &sink) = 0;

    // Select a loopback endpoint without changing system routing, when supported.
    virtual int set_capture_sink([[maybe_unused]] const std::string &sink) {
      return -1;
    }

    virtual std::unique_ptr<mic_t> microphone(const std::uint8_t *mapping, int channels, std::uint32_t sample_rate, std::uint32_t frame_size, bool continuous, bool host_audio_enabled) = 0;

    /**
     * @brief Check if the audio sink is available in the system.
     * @param sink Sink to be checked.
     * @returns True if available, false otherwise.
     */
    virtual bool is_sink_available(const std::string &sink) = 0;

    virtual std::optional<sink_t> sink_info() = 0;

    /**
     * @brief Restores the host audio sink after streaming stops.
     * @note Most platforms restore a single sink. Windows overrides this to
     *       restore the endpoint captured for each audio role.
     */
    virtual int restore_sink(const std::string &sink) {
      return set_sink(sink);
    }

    /**
     * @brief Resets the default audio device away from virtual streaming speakers.
     * Implementations may continue trying in the background to restore the
     * preferred device after moving the default away from virtual speakers.
     * @param preferred_device Device identifier (platform-specific, e.g. on Windows the
     *        endpoint device_id) of the device that should be restored as default. If
     *        empty, implementations fall back to letting the OS pick whatever non-virtual
     *        device is currently present.
     */
    virtual void reset_default_device([[maybe_unused]] const std::string &preferred_device = {}) {}

    virtual ~audio_control_t() = default;
  };

  /**
   * @brief Playback side of a virtual microphone fed by the streaming client.
   */
  class client_microphone_sink_t {
  public:
    /// Fills exactly `frames` mono samples at 48 kHz.
    using pull_t = std::function<void(float *output, std::size_t frames)>;

    virtual ~client_microphone_sink_t() = default;

    /**
     * @brief Wait (at most about 100 ms) for the device and play what it needs.
     * @return `false` once the device is gone and must be reopened.
     */
    virtual bool render(const pull_t &pull) = 0;
  };

#ifdef _WIN32
  /**
   * @brief Restore default microphones left changed by an interrupted session.
   */
  void restore_client_microphone_defaults();

  /**
   * @brief Find a virtual microphone, installing Steam's driver if allowed. May take seconds.
   * @param sink Configured playback device, or empty to detect one.
   */
  void prepare_client_microphone(const std::string &sink, bool install_driver);

  /**
   * @brief Result of the last preparation. Never blocks.
   */
  bool client_microphone_available();

  /**
   * @brief Open the virtual microphone. Must be used and destroyed on the calling thread.
   * @param sink Configured playback device, or empty to detect one.
   * @param set_default Make it the default microphone until the returned object is destroyed.
   */
  std::unique_ptr<client_microphone_sink_t> open_client_microphone(const std::string &sink, bool set_default);
#else
  inline void restore_client_microphone_defaults() {
  }

  inline void prepare_client_microphone([[maybe_unused]] const std::string &sink, [[maybe_unused]] bool install_driver) {
  }

  inline bool client_microphone_available() {
    return false;
  }

  inline std::unique_ptr<client_microphone_sink_t> open_client_microphone([[maybe_unused]] const std::string &sink, [[maybe_unused]] bool set_default) {
    return nullptr;
  }
#endif

}  // namespace platf
