/**
 * @file src/client_microphone.h
 * @brief Plays the client's microphone into a virtual microphone on the host.
 */
#pragma once

#include <string_view>

namespace client_microphone {

  /**
   * @brief Start the worker and prepare the virtual microphone in the background.
   * @details Also puts back default devices left behind by an earlier crash.
   */
  void start();

  /**
   * @brief Stop the worker and restore the host's default microphone.
   */
  void stop();

  /**
   * @brief Whether clients should be told that this host accepts a microphone.
   */
  bool supported();

  /**
   * @brief Queue a microphone packet.
   * @details Runs on the latency-sensitive control thread that also carries
   * gamepad input, so it only validates and queues; decoding and device work
   * happen on the worker.
   * @param session Identifies the sending session.
   * @param payload Control payload, see client_microphone_buffer.h.
   */
  void on_packet(const void *session, std::string_view payload);

  /**
   * @brief Release the virtual microphone if this session was using it.
   */
  void on_session_end(const void *session);

}  // namespace client_microphone
