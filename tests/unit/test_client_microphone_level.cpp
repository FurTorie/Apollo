/**
 * @file tests/unit/test_client_microphone_level.cpp
 * @brief Deterministic tests for the client microphone automatic gain.
 */
#include "../tests_common.h"

#include <cmath>
#include <src/client_microphone_level.h>
#include <vector>

using client_microphone::leveler_t;

namespace {
  constexpr float RATE = 48000;
  constexpr std::size_t BLOCK = 960;

  /// Feeds a sine for a while and returns the peak of the last block.
  float run(leveler_t &leveler, float amplitude, int blocks) {
    float peak = 0;
    for (int block = 0; block < blocks; ++block) {
      std::vector<float> samples(BLOCK);
      for (std::size_t x = 0; x < BLOCK; ++x) {
        samples[x] = amplitude * std::sin(2 * 3.14159265f * 200 * static_cast<float>(x) / RATE);
      }
      leveler.process(samples.data(), samples.size(), RATE);
      peak = 0;
      for (const auto sample : samples) {
        peak = std::max(peak, std::fabs(sample));
        EXPECT_LE(std::fabs(sample), 1.0f);
      }
    }
    return peak;
  }
}  // namespace

TEST(ClientMicrophoneLevel, RaisesAQuietVoiceToTheTarget) {
  leveler_t leveler;
  // -40 dB RMS needs 20 dB.
  run(leveler, 0.01f * std::sqrt(2.0f), 150);
  EXPECT_NEAR(leveler.gain_db(), 20.0f, 0.5f);
}

TEST(ClientMicrophoneLevel, LeavesALoudVoiceAlone) {
  leveler_t leveler;
  EXPECT_NEAR(run(leveler, 0.8f, 150), 0.8f, 0.01f);
}

TEST(ClientMicrophoneLevel, DoesNotAmplifySilenceOrExceedTheMaximum) {
  leveler_t leveler;
  run(leveler, 0.0005f, 200);
  EXPECT_FLOAT_EQ(leveler.gain_db(), 0.0f);
  run(leveler, 0.004f, 400);
  EXPECT_LE(leveler.gain_db(), leveler_t::MAX_GAIN_DB);
}

TEST(ClientMicrophoneLevel, NeverClipsASuddenShout) {
  leveler_t leveler;
  run(leveler, 0.01f, 200);
  ASSERT_GT(leveler.gain_db(), 15.0f);
  EXPECT_LE(run(leveler, 0.9f, 1), 0.91f);
}
