/**
 * @file src/video_pause.h
 * @brief Per-client suspension of video delivery.
 */
#pragma once

#include <atomic>

namespace stream {

  /**
   * @brief Stops sending video while a client is in the background.
   * @details The control thread pauses and resumes; the video sender asks for
   * each frame. After a resume, frames are held until one that decodes on its
   * own, because the client is missing every skipped reference.
   */
  class video_pause_t {
  public:
    void pause() {
      state_.store(state_e::paused, std::memory_order_release);
    }

    /**
     * @return `true` if delivery was paused and an IDR frame must be requested.
     */
    bool resume() {
      auto expected = state_e::paused;
      return state_.compare_exchange_strong(expected, state_e::waiting, std::memory_order_acq_rel);
    }

    /**
     * @param independent The frame decodes without any earlier frame.
     */
    bool should_send(bool independent) {
      auto state = state_.load(std::memory_order_acquire);
      if (state == state_e::waiting && independent) {
        // A concurrent pause wins.
        return state_.compare_exchange_strong(state, state_e::sending, std::memory_order_acq_rel);
      }
      return state == state_e::sending;
    }

  private:
    enum class state_e {
      sending,
      paused,
      waiting,
    };

    std::atomic<state_e> state_ {state_e::sending};
  };

}  // namespace stream
