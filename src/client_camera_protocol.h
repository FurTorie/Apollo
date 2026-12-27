/**
 * @file src/client_camera_protocol.h
 * @brief Wire format of the client camera connection.
 * @details
 * Greeting, client to host: MAGIC, session id (8 bytes), random nonce (6 bytes).
 * Answer, host to client: one byte, 1 if accepted.
 * Then messages: big-endian size, GCM tag (16 bytes), ciphertext.
 * Plaintext: type (1 = H.264 access unit), clockwise quarter turns, two zero bytes, Annex B data.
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
  constexpr std::size_t GREETING_SIZE = MAGIC_SIZE + ID_SIZE + NONCE_SIZE;
  constexpr std::size_t TAG_SIZE = 16;
  constexpr std::size_t FRAME_HEADER_SIZE = 4;
  constexpr std::size_t KEY_SIZE = 16;
  constexpr std::size_t MAX_MESSAGE = 2 * 1024 * 1024;
  constexpr std::string_view MAGIC {"VPCAM\x01\x00\x00", MAGIC_SIZE};
  constexpr std::string_view ID_LABEL = "VibepolloCameraId";
  constexpr std::string_view KEY_LABEL = "VibepolloCameraKey";

  using id_t = std::array<std::uint8_t, ID_SIZE>;
  using nonce_t = std::array<std::uint8_t, NONCE_SIZE>;
  using iv_t = std::array<std::uint8_t, 12>;

  struct greeting_t {
    id_t id;
    nonce_t nonce;
  };

  inline std::optional<greeting_t> parse_greeting(std::string_view data) {
    if (data.size() != GREETING_SIZE || data.substr(0, MAGIC_SIZE) != MAGIC) {
      return std::nullopt;
    }
    greeting_t greeting;
    std::memcpy(greeting.id.data(), data.data() + MAGIC_SIZE, ID_SIZE);
    std::memcpy(greeting.nonce.data(), data.data() + MAGIC_SIZE + ID_SIZE, NONCE_SIZE);
    return greeting;
  }

  /**
   * @return Size of the encrypted message that follows, or nothing if it is unacceptable.
   */
  inline std::optional<std::size_t> parse_size(const std::array<std::uint8_t, 4> &data) {
    const auto size = static_cast<std::size_t>(data[0]) << 24 | static_cast<std::size_t>(data[1]) << 16 | static_cast<std::size_t>(data[2]) << 8 | data[3];
    if (size <= TAG_SIZE + FRAME_HEADER_SIZE || size > MAX_MESSAGE) {
      return std::nullopt;
    }
    return size;
  }

  /**
   * @brief The counter never repeats within a connection, and the random nonce separates connections.
   */
  inline iv_t make_iv(const nonce_t &nonce, std::uint32_t counter) {
    iv_t iv {};
    std::memcpy(iv.data(), nonce.data(), nonce.size());
    iv[8] = static_cast<std::uint8_t>(counter >> 24);
    iv[9] = static_cast<std::uint8_t>(counter >> 16);
    iv[10] = static_cast<std::uint8_t>(counter >> 8);
    iv[11] = static_cast<std::uint8_t>(counter);
    return iv;
  }

  struct frame_t {
    std::uint32_t rotation;
    std::string_view h264;
  };

  inline std::optional<frame_t> parse_frame(std::string_view plaintext) {
    if (plaintext.size() <= FRAME_HEADER_SIZE || plaintext[0] != 1 || static_cast<std::uint8_t>(plaintext[1]) > 3) {
      return std::nullopt;
    }
    return frame_t {static_cast<std::uint8_t>(plaintext[1]), plaintext.substr(FRAME_HEADER_SIZE)};
  }
}  // namespace client_camera::protocol
