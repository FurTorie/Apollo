/**
 * @file src/client_microphone.cpp
 * @brief Client microphone reception, decoding and playback pacing.
 */
#include "client_microphone.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <opus/opus.h>

// local includes
#include "client_microphone_buffer.h"
#include "client_microphone_level.h"
#include "config.h"
#include "logging.h"
#include "platform/audio.h"
#include "platform/common.h"

using namespace std::literals;

namespace client_microphone {
  namespace {
    constexpr int SAMPLE_RATE = 48000;
    constexpr int DEFAULT_FRAME = SAMPLE_RATE / 50;  // 20 ms
    constexpr int MAX_FRAME = SAMPLE_RATE * 120 / 1000;
    constexpr int MAX_CONCEALED_FRAMES = 3;
    constexpr auto OWNER_TIMEOUT = 2s;
    constexpr auto RETRY_DELAY = 5s;
    constexpr auto PREPARE_RETRY = 5min;

    struct state_t {
      std::mutex mutex;
      std::condition_variable_any wake;
      const void *owner {nullptr};
      std::chrono::steady_clock::time_point last_packet;
      jitter_buffer_t buffer;
      std::jthread worker;
    };

    state_t &state() {
      static state_t instance;
      return instance;
    }

    /**
     * @brief Turns buffered packets into a continuous mono stream.
     */
    class decoder_t {
    public:
      decoder_t():
          decoder_ {opus_decoder_create(SAMPLE_RATE, 1, nullptr), opus_decoder_destroy} {
      }

      explicit operator bool() const {
        return decoder_ != nullptr;
      }

      void read(float *output, std::size_t frames) {
        while (frames > 0) {
          if (offset_ == available_) {
            refill();
          }
          const auto count = std::min(frames, available_ - offset_);
          std::copy_n(pcm_.begin() + static_cast<std::ptrdiff_t>(offset_), count, output);
          offset_ += count;
          output += count;
          frames -= count;
        }
      }

    private:
      void refill() {
        jitter_buffer_t::result_t next;
        {
          auto &shared = state();
          std::lock_guard lock {shared.mutex};
          next = shared.buffer.pop();
        }

        int decoded = 0;
        switch (next.kind) {
          using enum jitter_buffer_t::kind_e;
          case packet:
            conceal_left_ = 0;
            decoded = decode(next.data, MAX_FRAME, false);
            if (decoded > 0) {
              frame_ = decoded;
            }
            break;
          case lost:
            // An empty body makes Opus conceal; otherwise recover from the
            // redundant copy carried by the following packet.
            decoded = decode(next.data, frame_, !next.data.empty());
            break;
          case starved:
            conceal_left_ = MAX_CONCEALED_FRAMES;
            [[fallthrough]];
          case idle:
            if (conceal_left_ > 0) {
              --conceal_left_;
              decoded = decode({}, frame_, false);
            }
            break;
        }

        if (decoded <= 0) {
          decoded = frame_;
          std::fill_n(pcm_.begin(), decoded, 0.0f);
        }
        if (config::audio.mic_auto_gain) {
          leveler_.process(pcm_.data(), static_cast<std::size_t>(decoded), SAMPLE_RATE);
        }
        offset_ = 0;
        available_ = static_cast<std::size_t>(decoded);
      }

      int decode(const std::vector<std::uint8_t> &data, int frames, bool error_correction) {
        return opus_decode_float(
          decoder_.get(),
          data.empty() ? nullptr : data.data(),
          static_cast<opus_int32>(data.size()),
          pcm_.data(),
          frames,
          error_correction ? 1 : 0
        );
      }

      std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder_;
      std::array<float, MAX_FRAME> pcm_ {};
      leveler_t leveler_;
      std::size_t offset_ {0};
      std::size_t available_ {0};
      int frame_ {DEFAULT_FRAME};
      int conceal_left_ {0};
    };

    bool wanted(state_t &shared) {
      std::lock_guard lock {shared.mutex};
      return shared.owner != nullptr;
    }

    /**
     * @brief Play until the owning session ends.
     * @return `false` if the device failed and opening it should be retried later.
     */
    bool play(state_t &shared, const std::stop_token &stop) {
      decoder_t decoder;
      if (!decoder) {
        BOOST_LOG(error) << "Client microphone: couldn't create the Opus decoder"sv;
        return false;
      }
      auto sink = platf::open_client_microphone(config::audio.mic_sink, config::audio.mic_set_default);
      if (!sink) {
        return false;
      }

      const auto pull = [&decoder](float *output, std::size_t frames) {
        decoder.read(output, frames);
      };
      while (!stop.stop_requested() && wanted(shared)) {
        if (!sink->render(pull)) {
          BOOST_LOG(warning) << "Client microphone: the virtual microphone went away, reopening it"sv;
          return false;
        }
      }
      return true;
    }

    void run(const std::stop_token &stop) {
      platf::set_thread_name("client_microphone");
      auto &shared = state();

      platf::prepare_client_microphone(config::audio.mic_sink, config::audio.install_steam_drivers);
      platf::adjust_thread_priority(platf::thread_priority_e::high);

      while (!stop.stop_requested()) {
        {
          std::unique_lock lock {shared.mutex};
          const bool active = shared.wake.wait_for(lock, stop, PREPARE_RETRY, [&shared]() {
            return shared.owner != nullptr;
          });
          if (stop.stop_requested()) {
            break;
          }
          if (!active) {
            lock.unlock();
            // Steam may have been installed since the host started.
            if (!platf::client_microphone_available()) {
              platf::prepare_client_microphone(config::audio.mic_sink, config::audio.install_steam_drivers);
            }
            continue;
          }
        }

        if (!play(shared, stop)) {
          std::unique_lock lock {shared.mutex};
          shared.wake.wait_for(lock, stop, RETRY_DELAY, []() {
            return false;
          });
        }
      }
    }
  }  // namespace

  void start() {
    if (!config::audio.stream_mic) {
      // Defaults left behind by a crash must be restored even when disabled.
      platf::restore_client_microphone_defaults();
      return;
    }
    auto &shared = state();
    if (!shared.worker.joinable()) {
      shared.worker = std::jthread {run};
    }
  }

  void stop() {
    auto &shared = state();
    if (shared.worker.joinable()) {
      shared.worker.request_stop();
      shared.worker.join();
    }
  }

  bool supported() {
    return config::audio.stream_mic && platf::client_microphone_available();
  }

  void on_packet(const void *session, std::string_view payload) {
    if (!config::audio.stream_mic) {
      return;
    }
    const auto packet = parse_packet(payload);
    if (!packet) {
      BOOST_LOG(debug) << "Client microphone: ignoring a malformed packet"sv;
      return;
    }

    const auto *bytes = reinterpret_cast<const std::uint8_t *>(packet->opus.data());
    std::vector<std::uint8_t> data {bytes, bytes + packet->opus.size()};
    const auto now = std::chrono::steady_clock::now();

    auto &shared = state();
    bool started = false;
    {
      std::lock_guard lock {shared.mutex};
      if (shared.owner != session) {
        // One virtual microphone: a second client takes over only once the
        // current one has gone quiet.
        if (shared.owner && now - shared.last_packet < OWNER_TIMEOUT) {
          return;
        }
        started = shared.owner == nullptr;
        shared.owner = session;
        shared.buffer = {};
      }
      shared.last_packet = now;
      shared.buffer.push(packet->sequence, std::move(data));
    }
    if (started) {
      shared.wake.notify_all();
    }
  }

  void on_session_end(const void *session) {
    auto &shared = state();
    std::lock_guard lock {shared.mutex};
    if (shared.owner == session) {
      shared.owner = nullptr;
      shared.buffer = {};
    }
  }

}  // namespace client_microphone
