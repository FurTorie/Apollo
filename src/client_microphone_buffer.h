/**
 * @file src/client_microphone_buffer.h
 * @brief Wire parsing and adaptive jitter buffer for the client microphone.
 * @details Deliberately free of platform, codec and clock dependencies so the
 * timing decisions stay deterministic and unit-testable.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace client_microphone {

  constexpr std::size_t HEADER_SIZE = 4;  ///< [sequence high, sequence low, channels, flags]
  constexpr std::size_t MAX_OPUS_PACKET = 1275;  ///< Largest single Opus frame.

  struct packet_view_t {
    std::uint16_t sequence;
    std::string_view opus;
  };

  /**
   * @brief Validate a 0x3003 control payload.
   * @return The packet, or nothing when it is malformed.
   */
  inline std::optional<packet_view_t> parse_packet(std::string_view payload) {
    if (payload.size() <= HEADER_SIZE || payload.size() > HEADER_SIZE + MAX_OPUS_PACKET) {
      return std::nullopt;
    }
    const auto byte = [&](std::size_t index) {
      return static_cast<std::uint8_t>(payload[index]);
    };
    // Only mono without flags is defined today.
    if (byte(2) != 1 || byte(3) != 0) {
      return std::nullopt;
    }
    return packet_view_t {
      static_cast<std::uint16_t>((byte(0) << 8) | byte(1)),
      payload.substr(HEADER_SIZE),
    };
  }

  /**
   * @brief Reorders packets and absorbs network jitter.
   * @details pop() is called once per packet duration of playback. The depth
   * target rises after a short dropout and relaxes again on a steady network,
   * and a persistent backlog is trimmed so latency cannot accumulate.
   */
  class jitter_buffer_t {
  public:
    static constexpr std::size_t MIN_TARGET = 2;
    static constexpr std::size_t MAX_TARGET = 8;
    static constexpr std::size_t MAX_DEPTH = 25;
    static constexpr int RESYNC_DISTANCE = 100;
    static constexpr int SHORT_DROPOUT_POPS = 50;
    static constexpr int TRIM_WINDOW_POPS = 100;
    static constexpr int RELAX_POPS = 1500;

    enum class kind_e {
      idle,  ///< Nothing to play: buffering, or the client is muted.
      packet,  ///< Decode `data`.
      lost,  ///< Conceal one packet. `data` holds the following packet when its FEC can help.
      starved,  ///< Ran dry; conceal briefly, then output silence.
    };

    struct result_t {
      kind_e kind {kind_e::idle};
      std::vector<std::uint8_t> data;
    };

    void push(std::uint16_t sequence, std::vector<std::uint8_t> data) {
      if (!synced_) {
        next_ = sequence;
        synced_ = true;
      }

      auto distance = static_cast<std::int16_t>(static_cast<std::uint16_t>(sequence - next_));
      if (distance > RESYNC_DISTANCE || distance < -RESYNC_DISTANCE) {
        // The client restarted its microphone.
        packets_.clear();
        playing_ = false;
        idle_pops_ = SHORT_DROPOUT_POPS;
        next_ = sequence;
        position_ = 0;
        distance = 0;
      }
      if (distance < 0) {
        // Before playback starts an earlier packet simply becomes the new head.
        if (playing_ || started_) {
          return;
        }
        next_ = sequence;
        position_ += distance;
        distance = 0;
      }

      packets_.emplace(position_ + distance, std::move(data));
      while (packets_.size() > MAX_DEPTH) {
        drop_head();
      }
    }

    result_t pop() {
      if (!playing_) {
        ++idle_pops_;
        if (packets_.size() < target_) {
          return {};
        }
        if (started_ && idle_pops_ <= SHORT_DROPOUT_POPS) {
          // A short gap was jitter, not a muted microphone.
          target_ = std::min(target_ + 1, MAX_TARGET);
        }
        playing_ = true;
        started_ = true;
        steady_pops_ = 0;
        reset_trim_window();
        // Whatever is missing before the first queued packet is stale by now.
        advance_to(packets_.begin()->first);
      }

      if (packets_.empty()) {
        playing_ = false;
        idle_pops_ = 0;
        return {kind_e::starved, {}};
      }

      trim_backlog();
      if (++steady_pops_ >= RELAX_POPS) {
        steady_pops_ = 0;
        target_ = std::max(target_ - 1, MIN_TARGET);
      }

      const auto head = packets_.begin();
      if (head->first == position_) {
        result_t result {kind_e::packet, std::move(head->second)};
        packets_.erase(head);
        advance_to(position_ + 1);
        return result;
      }

      result_t result {kind_e::lost, {}};
      if (head->first == position_ + 1) {
        result.data = head->second;
      }
      advance_to(position_ + 1);
      return result;
    }

    std::size_t depth() const {
      return packets_.size();
    }

    std::size_t target() const {
      return target_;
    }

  private:
    void advance_to(std::int64_t position) {
      next_ = static_cast<std::uint16_t>(next_ + static_cast<std::uint16_t>(position - position_));
      position_ = position;
    }

    void drop_head() {
      const auto position = packets_.begin()->first;
      packets_.erase(packets_.begin());
      advance_to(position + 1);
    }

    void reset_trim_window() {
      window_pops_ = 0;
      window_min_depth_ = MAX_DEPTH;
    }

    void trim_backlog() {
      window_min_depth_ = std::min(window_min_depth_, packets_.size());
      if (++window_pops_ < TRIM_WINDOW_POPS) {
        return;
      }
      // Even the shallowest moment held more than needed, so this is latency
      // (clock drift or a past burst) rather than useful protection.
      if (window_min_depth_ > target_ + 1 && packets_.size() > 1) {
        drop_head();
      }
      reset_trim_window();
    }

    std::map<std::int64_t, std::vector<std::uint8_t>> packets_;  ///< Keyed by unwrapped sequence.
    std::int64_t position_ {0};  ///< Unwrapped position of next_.
    std::uint16_t next_ {0};
    std::size_t target_ {MIN_TARGET};
    std::size_t window_min_depth_ {MAX_DEPTH};
    int window_pops_ {0};
    int steady_pops_ {0};
    int idle_pops_ {0};
    bool synced_ {false};
    bool playing_ {false};
    bool started_ {false};
  };

}  // namespace client_microphone
