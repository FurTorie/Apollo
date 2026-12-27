/**
 * @file src/client_camera_protocol.h
 * @brief Wire format of the client camera connection.
 * @details
 * Greeting, client to host: MAGIC, session id (8 bytes), random nonce (6 bytes), offered cameras.
 * Answer, host to client: one byte, 1 if accepted.
 * Then messages in both directions: big-endian size, GCM tag (16 bytes), ciphertext.
 * Every plaintext starts with 4 bytes, and unused ones are zero:
 * - FRAME, client to host: type, clockwise quarter turns, camera index, then an H.264 access unit (Annex B).
 * - DEMAND, host to client: type, cameras in use. Sent on every change and at least every 2 seconds.
 * - ALIVE, client to host: type. Answers each DEMAND.
 * Sets of cameras are bit masks: 1 = front, 2 = back.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace client_camera::protocol {
  constexpr std::size_t MAGIC_SIZE = 8;
  constexpr std::size_t ID_SIZE = 8;
  constexpr std::size_t NONCE_SIZE = 6;
  constexpr std::size_t GREETING_SIZE = MAGIC_SIZE + ID_SIZE + NONCE_SIZE + 1;
  constexpr std::size_t TAG_SIZE = 16;
  constexpr std::size_t FRAME_HEADER_SIZE = 4;
  constexpr std::size_t KEY_SIZE = 16;
  constexpr std::size_t MAX_MESSAGE = 2 * 1024 * 1024;
  constexpr std::string_view MAGIC {"VPCAM\x02\x00\x00", MAGIC_SIZE};
  constexpr std::string_view ID_LABEL = "VibepolloCameraId";
  constexpr std::string_view KEY_LABEL = "VibepolloCameraKey";

  constexpr std::uint32_t CAMERAS = 2;
  constexpr std::uint32_t ALL_CAMERAS = (1U << CAMERAS) - 1;

  enum type_e : std::uint8_t {
    FRAME = 1,
    DEMAND = 2,
    ALIVE = 3,
  };

  // Both directions share a key and a nonce, so the direction is part of the IV.
  enum class direction_e : std::uint8_t {
    client_to_host = 0,
    host_to_client = 1,
  };

  using id_t = std::array<std::uint8_t, ID_SIZE>;
  using nonce_t = std::array<std::uint8_t, NONCE_SIZE>;
  using iv_t = std::array<std::uint8_t, 12>;

  struct greeting_t {
    id_t id;
    nonce_t nonce;
    std::uint32_t cameras;
  };

  inline std::optional<greeting_t> parse_greeting(std::string_view data) {
    if (data.size() != GREETING_SIZE || data.substr(0, MAGIC_SIZE) != MAGIC) {
      return std::nullopt;
    }
    greeting_t greeting;
    std::memcpy(greeting.id.data(), data.data() + MAGIC_SIZE, ID_SIZE);
    std::memcpy(greeting.nonce.data(), data.data() + MAGIC_SIZE + ID_SIZE, NONCE_SIZE);
    greeting.cameras = static_cast<std::uint8_t>(data.back()) & ALL_CAMERAS;
    if (!greeting.cameras) {
      return std::nullopt;
    }
    return greeting;
  }

  /**
   * @return Size of the encrypted message that follows, or nothing if it is unacceptable.
   */
  inline std::optional<std::size_t> parse_size(const std::array<std::uint8_t, 4> &data) {
    const auto size = static_cast<std::size_t>(data[0]) << 24 | static_cast<std::size_t>(data[1]) << 16 | static_cast<std::size_t>(data[2]) << 8 | data[3];
    if (size < TAG_SIZE + FRAME_HEADER_SIZE || size > MAX_MESSAGE) {
      return std::nullopt;
    }
    return size;
  }

  /**
   * @brief The counter never repeats within a connection, and the random nonce separates connections.
   */
  inline iv_t make_iv(const nonce_t &nonce, direction_e direction, std::uint32_t counter) {
    iv_t iv {};
    std::memcpy(iv.data(), nonce.data(), nonce.size());
    iv[6] = static_cast<std::uint8_t>(direction);
    iv[8] = static_cast<std::uint8_t>(counter >> 24);
    iv[9] = static_cast<std::uint8_t>(counter >> 16);
    iv[10] = static_cast<std::uint8_t>(counter >> 8);
    iv[11] = static_cast<std::uint8_t>(counter);
    return iv;
  }

  struct frame_t {
    std::uint32_t camera;
    std::uint32_t rotation;
    std::string_view h264;
  };

  inline std::optional<frame_t> parse_frame(std::string_view plaintext) {
    if (plaintext.size() <= FRAME_HEADER_SIZE || plaintext[0] != FRAME || static_cast<std::uint8_t>(plaintext[1]) > 3 || static_cast<std::uint8_t>(plaintext[2]) >= CAMERAS) {
      return std::nullopt;
    }
    return frame_t {static_cast<std::uint8_t>(plaintext[2]), static_cast<std::uint8_t>(plaintext[1]), plaintext.substr(FRAME_HEADER_SIZE)};
  }

  inline bool is_alive(std::string_view plaintext) {
    return plaintext.size() == FRAME_HEADER_SIZE && plaintext[0] == ALIVE;
  }

  inline std::array<char, FRAME_HEADER_SIZE> make_demand(std::uint32_t cameras) {
    return {static_cast<char>(DEMAND), static_cast<char>(cameras), 0, 0};
  }
}  // namespace client_camera::protocol
