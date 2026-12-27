/**
 * @file tests/unit/test_video_pause.cpp
 * @brief Deterministic tests for per-client video suspension.
 */
#include "../tests_common.h"

#include <src/video_pause.h>

using stream::video_pause_t;

TEST(VideoPause, SendsEverythingByDefault) {
  video_pause_t pause;
  EXPECT_TRUE(pause.should_send(false));
  EXPECT_TRUE(pause.should_send(true));
  EXPECT_FALSE(pause.resume());
}

TEST(VideoPause, SendsNothingWhilePaused) {
  video_pause_t pause;
  pause.pause();
  EXPECT_FALSE(pause.should_send(false));
  EXPECT_FALSE(pause.should_send(true));
}

TEST(VideoPause, ResumesOnAnIndependentFrame) {
  video_pause_t pause;
  pause.pause();
  EXPECT_TRUE(pause.resume());
  EXPECT_FALSE(pause.resume());
  EXPECT_FALSE(pause.should_send(false));
  EXPECT_TRUE(pause.should_send(true));
  EXPECT_TRUE(pause.should_send(false));
}

TEST(VideoPause, CanPauseAgainBeforeTheIndependentFrame) {
  video_pause_t pause;
  pause.pause();
  pause.resume();
  pause.pause();
  EXPECT_FALSE(pause.should_send(true));
  EXPECT_TRUE(pause.resume());
}
