/**
 * @file tests/unit/test_client_camera_protocol.cpp
 * @brief Tests for the client camera wire format.
 */
#include "../tests_common.h"

#include <set>
#include <src/client_camera_protocol.h>
#include <string>

using namespace client_camera::protocol;

TEST(ClientCameraProtocol, ParsesOnlyAnExactGreeting) {
  const std::string valid = std::string {MAGIC} + "identity" + "nonce!" + "\x03";
  const auto greeting = parse_greeting(valid);
  ASSERT_TRUE(greeting);
  EXPECT_EQ(std::string(greeting->id.begin(), greeting->id.end()), "identity");
  EXPECT_EQ(std::string(greeting->nonce.begin(), greeting->nonce.end()), "nonce!");
  EXPECT_EQ(greeting->cameras, 3U);
  EXPECT_FALSE(parse_greeting(valid.substr(0, valid.size() - 1) + "\x04"));
  EXPECT_FALSE(parse_greeting(valid + "x"));
  EXPECT_FALSE(parse_greeting(valid.substr(1) + "x"));
  EXPECT_FALSE(parse_greeting({}));
}

TEST(ClientCameraProtocol, BoundsMessageSizes) {
  EXPECT_EQ(parse_size({0, 0, 1, 2}), 258U);
  EXPECT_EQ(parse_size({0, 0x20, 0, 0}), MAX_MESSAGE);
  EXPECT_FALSE(parse_size({0, 0x20, 0, 1}));
  EXPECT_FALSE(parse_size({0xff, 0xff, 0xff, 0xff}));
  EXPECT_FALSE(parse_size({0, 0, 0, TAG_SIZE + FRAME_HEADER_SIZE - 1}));
}

TEST(ClientCameraProtocol, NeverRepeatsAnInitializationVector) {
  const nonce_t first {1, 2, 3, 4, 5, 6};
  const nonce_t second {1, 2, 3, 4, 5, 7};
  std::set<iv_t> seen;
  for (const std::uint32_t counter : {0U, 1U, 255U, 256U, 65536U, 16777216U, 0xffffffffU}) {
    for (const auto direction : {direction_e::client_to_host, direction_e::host_to_client}) {
      EXPECT_TRUE(seen.insert(make_iv(first, direction, counter)).second);
      EXPECT_TRUE(seen.insert(make_iv(second, direction, counter)).second);
    }
  }
}

TEST(ClientCameraProtocol, ValidatesFrames) {
  // The frame refers to the message, which must outlive it.
  const auto message = std::string {"\x01\x03\x01\x00" "data", 8};
  const auto frame = parse_frame(message);
  ASSERT_TRUE(frame);
  EXPECT_EQ(frame->rotation, 3U);
  EXPECT_EQ(frame->camera, 1U);
  EXPECT_FALSE(parse_frame(std::string {"\x01\x00\x02\x00" "data", 8}));
  EXPECT_EQ(frame->h264, "data");
  EXPECT_FALSE(parse_frame(std::string {"\x01\x04\x00\x00" "data", 8}));
  EXPECT_FALSE(parse_frame(std::string {"\x02\x00\x00\x00" "data", 8}));
  EXPECT_FALSE(parse_frame(std::string {"\x01\x00\x00\x00", 4}));
}

TEST(ClientCameraProtocol, ExchangesDemandAndAlive) {
  EXPECT_EQ(make_demand(2), (std::array<char, 4> {2, 2, 0, 0}));
  EXPECT_TRUE(is_alive(std::string {"\x03\x00\x00\x00", 4}));
  EXPECT_FALSE(is_alive(std::string {"\x03\x00\x00\x00\x00", 5}));
  EXPECT_FALSE(is_alive(std::string {"\x01\x00\x00\x00", 4}));
}
