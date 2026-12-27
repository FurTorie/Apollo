/**
 * @file src/client_camera.h
 * @brief Shows a client's cameras as webcams on the host.
 * @details The client connects to a TCP port of its own, so that camera traffic
 * never delays gamepad input on the control stream. Everything it sends after
 * the greeting is encrypted with a key derived from the session key. The host
 * tells it which webcams are in use, and the client films only those.
 */
#pragma once

#include "crypto.h"

#include <string_view>

namespace client_camera {

  /**
   * @brief Start listening for cameras of connected clients.
   */
  void start();

  /**
   * @brief Stop listening and remove the webcam.
   */
  void stop();

  /**
   * @brief Whether clients should be told that this host accepts a camera.
   */
  bool supported();

  /**
   * @brief Allow a session to send its camera.
   * @param session Identifies the session.
   * @param key Session key shared with the client.
   */
  void add_session(const void *session, const crypto::aes_t &key);

  /**
   * @brief Revoke a session. Its camera is disconnected shortly after.
   */
  void remove_session(const void *session);

}  // namespace client_camera
