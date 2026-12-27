/**
 * @file tests/unit/test_client_microphone_buffer.cpp
 * @brief Deterministic tests for the client microphone jitter buffer.
 */
#include "../tests_common.h"

#include <src/client_microphone_buffer.h>
#include <string>

using namespace client_microphone;
using kind_e = jitter_buffer_t::kind_e;

namespace {
  std::vector<std::uint8_t> body(int value) {
    return {static_cast<std::uint8_t>(value)};
  }

  void expect_packet(jitter_buffer_t &buffer, int value) {
    const auto result = buffer.pop();
    ASSERT_EQ(result.kind, kind_e::packet);
    ASSERT_EQ(result.data, body(value));
  }
}  // namespace

TEST(ClientMicrophoneBuffer, ParsesBigEndianSequence) {
  const std::string payload {"\x12\x34\x01\x00opus", 8};
  const auto packet = parse_packet(payload);
  ASSERT_TRUE(packet);
  EXPECT_EQ(packet->sequence, 0x1234);
  EXPECT_EQ(packet->opus, "opus");
}

TEST(ClientMicrophoneBuffer, RejectsMalformedPackets) {
  EXPECT_FALSE(parse_packet({}));
  EXPECT_FALSE(parse_packet(std::string {"\x00\x01\x01\x00", 4}));
  EXPECT_FALSE(parse_packet(std::string {"\x00\x01\x02\x00x", 5}));
  EXPECT_FALSE(parse_packet(std::string {"\x00\x01\x01\x01x", 5}));
  EXPECT_FALSE(parse_packet(std::string {"\x00\x00\x01\x00", 4} + std::string(MAX_OPUS_PACKET + 1, 'x')));
}

TEST(ClientMicrophoneBuffer, PrebuffersThenReordersAcrossWraparound) {
  jitter_buffer_t buffer;
  buffer.push(65535, body(1));
  EXPECT_EQ(buffer.pop().kind, kind_e::idle);
  buffer.push(1, body(3));
  buffer.push(0, body(2));
  expect_packet(buffer, 1);
  expect_packet(buffer, 2);
  expect_packet(buffer, 3);
  EXPECT_EQ(buffer.pop().kind, kind_e::starved);
  EXPECT_EQ(buffer.pop().kind, kind_e::idle);
}

TEST(ClientMicrophoneBuffer, AcceptsAnEarlierFirstPacket) {
  jitter_buffer_t buffer;
  buffer.push(11, body(2));
  buffer.push(10, body(1));
  expect_packet(buffer, 1);
  expect_packet(buffer, 2);
}

TEST(ClientMicrophoneBuffer, OffersTheNextPacketForErrorCorrection) {
  jitter_buffer_t buffer;
  buffer.push(0, body(0));
  buffer.push(2, body(2));
  expect_packet(buffer, 0);
  const auto lost = buffer.pop();
  EXPECT_EQ(lost.kind, kind_e::lost);
  EXPECT_EQ(lost.data, body(2));
  // Too late to play, and it must not disturb the order.
  buffer.push(1, body(1));
  expect_packet(buffer, 2);
}

TEST(ClientMicrophoneBuffer, ShortDropoutRaisesTargetButMuteDoesNot) {
  jitter_buffer_t buffer;
  buffer.push(0, body(0));
  buffer.push(1, body(1));
  expect_packet(buffer, 0);
  expect_packet(buffer, 1);
  EXPECT_EQ(buffer.pop().kind, kind_e::starved);
  buffer.push(2, body(2));
  buffer.push(3, body(3));
  expect_packet(buffer, 2);
  EXPECT_EQ(buffer.target(), jitter_buffer_t::MIN_TARGET + 1);

  expect_packet(buffer, 3);
  EXPECT_EQ(buffer.pop().kind, kind_e::starved);
  for (int x = 0; x < jitter_buffer_t::SHORT_DROPOUT_POPS; ++x) {
    EXPECT_EQ(buffer.pop().kind, kind_e::idle);
  }
  for (std::uint16_t sequence = 4; sequence < 7; ++sequence) {
    buffer.push(sequence, body(sequence));
  }
  expect_packet(buffer, 4);
  EXPECT_EQ(buffer.target(), jitter_buffer_t::MIN_TARGET + 1);
}

TEST(ClientMicrophoneBuffer, ResynchronizesAfterClientRestart) {
  jitter_buffer_t buffer;
  buffer.push(5000, body(1));
  buffer.push(5001, body(2));
  expect_packet(buffer, 1);
  buffer.push(0, body(8));
  buffer.push(1, body(9));
  expect_packet(buffer, 8);
  expect_packet(buffer, 9);
}

TEST(ClientMicrophoneBuffer, BoundsAndTrimsBacklog) {
  jitter_buffer_t buffer;
  std::uint16_t sequence = 0;
  for (; sequence < 60; ++sequence) {
    buffer.push(sequence, body(sequence));
  }
  EXPECT_EQ(buffer.depth(), jitter_buffer_t::MAX_DEPTH);
  // A steady one-in one-out stream must still work the old burst off.
  for (int x = 0; x < jitter_buffer_t::TRIM_WINDOW_POPS * 30; ++x) {
    EXPECT_EQ(buffer.pop().kind, kind_e::packet);
    buffer.push(sequence, body(sequence & 0xFF));
    ++sequence;
  }
  EXPECT_LE(buffer.depth(), jitter_buffer_t::MIN_TARGET + 3);
}
