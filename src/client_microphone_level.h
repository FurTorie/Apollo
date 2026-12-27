/**
 * @file src/client_microphone_level.h
 * @brief Automatic gain for the client microphone.
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace client_microphone {

  /**
   * @brief Raises a quiet voice to a comfortable level.
   * @details Phones and tablets deliver very different levels. The gain follows
   * speech only, so silence isn't pumped up, and it never attenuates a voice
   * that is already loud enough.
   */
  class leveler_t {
  public:
    static constexpr float TARGET_DB = -20.0f;
    static constexpr float MAX_GAIN_DB = 24.0f;
    static constexpr float SPEECH_DB = -55.0f;  ///< Quieter blocks leave the gain alone.
    static constexpr float PEAK_LIMIT = 0.9f;
    static constexpr float RAISE_DB_PER_SECOND = 12.0f;
    static constexpr float LOWER_DB_PER_SECOND = 40.0f;

    void process(float *samples, std::size_t frames, float sample_rate) {
      if (frames == 0) {
        return;
      }
      float peak = 0;
      double energy = 0;
      for (std::size_t x = 0; x < frames; ++x) {
        peak = std::max(peak, std::fabs(samples[x]));
        energy += static_cast<double>(samples[x]) * samples[x];
      }

      const auto level_db = static_cast<float>(10.0 * std::log10(energy / static_cast<double>(frames) + 1e-12));
      auto gain_db = gain_db_;
      if (level_db > SPEECH_DB) {
        const auto seconds = static_cast<float>(frames) / sample_rate;
        const auto wanted = std::clamp(TARGET_DB - level_db, 0.0f, MAX_GAIN_DB);
        gain_db += std::clamp(wanted - gain_db, -LOWER_DB_PER_SECOND * seconds, RAISE_DB_PER_SECOND * seconds);
      }

      // A sudden loud syllable must not clip, whatever the smoothed gain says.
      if (peak > 0) {
        const auto headroom_db = 20.0f * std::log10(PEAK_LIMIT / peak);
        gain_db = std::min(gain_db, std::max(headroom_db, 0.0f));
      }

      const auto to = std::pow(10.0f, gain_db / 20.0f);
      // Rising gains ramp across the block to avoid clicks. Falling ones apply
      // from its first sample, because the peak may be there.
      const auto from = std::min(gain_, to);
      const auto step = (to - from) / static_cast<float>(frames);
      for (std::size_t x = 0; x < frames; ++x) {
        samples[x] *= from + step * static_cast<float>(x + 1);
      }
      gain_db_ = gain_db;
      gain_ = to;
    }

    float gain_db() const {
      return gain_db_;
    }

  private:
    float gain_db_ {0};
    float gain_ {1};
  };

}  // namespace client_microphone
