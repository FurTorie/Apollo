/**
 * @file src/client_camera.cpp
 * @brief Client camera reception.
 */
#include "client_camera.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "client_camera_protocol.h"
#include "config.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#include "stream.h"
#include "utility.h"

#ifdef _WIN32
  #include "platform/windows/misc.h"
  #include "tools/client_camera/camera_api.h"
#endif

using namespace std::literals;
using boost::asio::ip::tcp;

namespace client_camera {
  namespace {
    constexpr auto GREETING_TIMEOUT = 3s;
    constexpr auto FRAME_TIMEOUT = 5s;
    constexpr auto POLL_INTERVAL = 200ms;

    struct credentials_t {
      protocol::id_t id;
      crypto::aes_t key;
    };

    struct state_t {
      std::mutex mutex;
      std::unordered_map<const void *, credentials_t> sessions;
      std::jthread server;
    };

    state_t &state() {
      static state_t instance;
      return instance;
    }

    credentials_t derive(const crypto::aes_t &key) {
      const auto digest = [&key](std::string_view label) {
        std::string input {label};
        input.append(reinterpret_cast<const char *>(key.data()), key.size());
        return crypto::hash(input);
      };
      const auto id = digest(protocol::ID_LABEL);
      const auto secret = digest(protocol::KEY_LABEL);
      credentials_t credentials {{}, crypto::aes_t(protocol::KEY_SIZE)};
      std::copy_n(id.begin(), protocol::ID_SIZE, credentials.id.begin());
      std::copy_n(secret.begin(), protocol::KEY_SIZE, credentials.key.begin());
      return credentials;
    }

#ifdef _WIN32
    std::filesystem::path library_path() {
      return platf::appdata().parent_path() / "tools" / "vibepollo_camera.dll";
    }

    /**
     * @brief The virtual webcam. Used from the server thread only.
     */
    class webcam_t {
    public:
      ~webcam_t() {
        if (camera_) {
          close_(camera_);
        }
        // The library stays loaded: Windows may still be using its class factory.
      }

      /**
       * @brief Creates the webcam if needed. It then stays, black between uses, so that applications keep it selected.
       */
      bool ready() {
        return camera_ || open();
      }

      void show(const protocol::frame_t &frame) {
        const auto status = submit_(camera_, reinterpret_cast<const std::uint8_t *>(frame.h264.data()), static_cast<std::uint32_t>(frame.h264.size()), frame.rotation);
        if (FAILED(status)) {
          BOOST_LOG(debug) << "Client camera: couldn't decode a frame: 0x"sv << util::hex(status).to_string_view();
        }
      }

    private:
      bool open() {
        const auto library = LoadLibraryExW(library_path().c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!library) {
          BOOST_LOG(warning) << "Client camera: couldn't load the camera library: "sv << GetLastError();
          return false;
        }
        const auto find = [library](const char *name) {
          return reinterpret_cast<void *>(GetProcAddress(library, name));
        };
        const auto open_camera = reinterpret_cast<client_camera_open_fn>(find("client_camera_open"));
        submit_ = reinterpret_cast<client_camera_submit_fn>(find("client_camera_submit"));
        close_ = reinterpret_cast<client_camera_close_fn>(find("client_camera_close"));
        if (!open_camera || !submit_ || !close_) {
          BOOST_LOG(warning) << "Client camera: the camera library is incompatible"sv;
          return false;
        }
        const auto status = open_camera(0, &camera_);
        if (FAILED(status)) {
          camera_ = nullptr;
          BOOST_LOG(warning) << "Client camera: Windows refused the virtual camera: 0x"sv << util::hex(status).to_string_view();
          return false;
        }
        BOOST_LOG(info) << "Client camera: ready, applications can use [Artemis]"sv;
        return true;
      }

      client_camera_t *camera_ {nullptr};
      client_camera_submit_fn submit_ {nullptr};
      client_camera_close_fn close_ {nullptr};
    };

    bool system_supported() {
      // Virtual cameras appeared with Windows 11 (build 22000).
      std::error_code ignored;
      return platf::is_windows_11_or_later() && std::filesystem::exists(library_path(), ignored);
    }
#else
    class webcam_t {
    public:
      bool ready() {
        return false;
      }

      void show([[maybe_unused]] const protocol::frame_t &frame) {
      }
    };

    bool system_supported() {
      return false;
    }
#endif

    /**
     * @brief Runs one asynchronous operation at a time, so that waiting can be interrupted.
     */
    class connection_t {
    public:
      connection_t(boost::asio::io_context &context, tcp::socket socket, std::stop_token stop):
          context_ {context},
          socket_ {std::move(socket)},
          stop_ {std::move(stop)} {
      }

      template<class Alive>
      bool read(void *data, std::size_t size, std::chrono::steady_clock::duration timeout, const Alive &alive) {
        bool done = false;
        boost::system::error_code result;
        boost::asio::async_read(socket_, boost::asio::buffer(data, size), [&](const boost::system::error_code &ec, std::size_t) {
          result = ec;
          done = true;
        });
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!done) {
          context_.restart();
          context_.run_one_for(POLL_INTERVAL);
          if (!done && (stop_.stop_requested() || std::chrono::steady_clock::now() >= deadline || !alive())) {
            boost::system::error_code ignored;
            socket_.close(ignored);
            // The handler refers to this frame, so it has to run before returning.
            while (!done) {
              context_.restart();
              context_.run_one();
            }
            return false;
          }
        }
        return !result;
      }

      bool write(std::uint8_t value) {
        boost::system::error_code ec;
        boost::asio::write(socket_, boost::asio::buffer(&value, 1), ec);
        return !ec;
      }

    private:
      boost::asio::io_context &context_;
      tcp::socket socket_;
      std::stop_token stop_;
    };

    std::pair<const void *, crypto::aes_t> find_session(const protocol::id_t &id) {
      auto &shared = state();
      std::lock_guard lock {shared.mutex};
      for (const auto &[session, credentials] : shared.sessions) {
        if (credentials.id == id) {
          return {session, credentials.key};
        }
      }
      return {nullptr, {}};
    }

    bool is_connected(const void *session, const protocol::id_t &id) {
      auto &shared = state();
      std::lock_guard lock {shared.mutex};
      const auto found = shared.sessions.find(session);
      return found != shared.sessions.end() && found->second.id == id;
    }

    void serve(connection_t &connection, webcam_t &webcam) {
      std::array<char, protocol::GREETING_SIZE> raw;
      if (!connection.read(raw.data(), raw.size(), GREETING_TIMEOUT, [] {
            return true;
          })) {
        return;
      }
      const auto greeting = protocol::parse_greeting({raw.data(), raw.size()});
      const auto [session, key] = greeting ? find_session(greeting->id) : std::pair<const void *, crypto::aes_t> {};
      if (!session) {
        BOOST_LOG(debug) << "Client camera: rejected an unknown connection"sv;
        connection.write(0);
        return;
      }
      // Refusing lets the client tell its user, instead of filming for nothing.
      if (!webcam.ready()) {
        connection.write(0);
        return;
      }
      if (!connection.write(1)) {
        return;
      }
      BOOST_LOG(info) << "Client camera: connected"sv;

      const auto alive = [session, id = greeting->id] {
        return is_connected(session, id);
      };
      crypto::cipher::gcm_t cipher {key, false};
      std::vector<char> message;
      std::vector<std::uint8_t> plaintext;
      for (std::uint32_t counter = 0;; ++counter) {
        std::array<std::uint8_t, 4> size_bytes;
        if (!connection.read(size_bytes.data(), size_bytes.size(), FRAME_TIMEOUT, alive)) {
          break;
        }
        const auto size = protocol::parse_size(size_bytes);
        if (!size) {
          BOOST_LOG(warning) << "Client camera: invalid message size"sv;
          break;
        }
        message.resize(*size);
        if (!connection.read(message.data(), message.size(), FRAME_TIMEOUT, alive)) {
          break;
        }
        const auto iv_bytes = protocol::make_iv(greeting->nonce, counter);
        crypto::aes_t iv {iv_bytes.begin(), iv_bytes.end()};
        if (cipher.decrypt({message.data(), message.size()}, plaintext, &iv)) {
          BOOST_LOG(warning) << "Client camera: couldn't decrypt a message"sv;
          break;
        }
        const auto frame = protocol::parse_frame({reinterpret_cast<const char *>(plaintext.data()), plaintext.size()});
        if (!frame) {
          BOOST_LOG(warning) << "Client camera: invalid message"sv;
          break;
        }
        webcam.show(*frame);
        if (counter == std::numeric_limits<std::uint32_t>::max()) {
          break;
        }
      }
      BOOST_LOG(info) << "Client camera: disconnected"sv;
    }

    void run(const std::stop_token &stop) {
      platf::set_thread_name("client_camera");
      const auto port = net::map_port(stream::CAMERA_PORT);
      boost::asio::io_context context;
      tcp::acceptor acceptor {context};
      try {
        const auto family = net::af_from_enum_string(config::sunshine.address_family);
        const tcp::endpoint endpoint {boost::asio::ip::make_address(net::get_bind_address(family)), port};
        acceptor.open(endpoint.protocol());
        if (endpoint.address().is_v6() && family == net::af_e::BOTH) {
          acceptor.set_option(boost::asio::ip::v6_only {false});
        }
        acceptor.bind(endpoint);
        acceptor.listen();
      } catch (const std::exception &error) {
        BOOST_LOG(warning) << "Client camera: couldn't listen on port "sv << port << ": "sv << error.what();
        return;
      }

      webcam_t webcam;
      while (!stop.stop_requested()) {
        tcp::socket socket {context};
        bool done = false;
        boost::system::error_code result;
        acceptor.async_accept(socket, [&](const boost::system::error_code &ec) {
          result = ec;
          done = true;
        });
        while (!done) {
          context.restart();
          context.run_one_for(POLL_INTERVAL);
          if (!done && stop.stop_requested()) {
            boost::system::error_code ignored;
            acceptor.close(ignored);
            while (!done) {
              context.restart();
              context.run_one();
            }
          }
        }
        if (result) {
          if (!stop.stop_requested()) {
            std::this_thread::sleep_for(POLL_INTERVAL);
          }
          continue;
        }
        // One webcam, so one client at a time. The next one waits in the backlog.
        connection_t connection {context, std::move(socket), stop};
        serve(connection, webcam);
      }
    }
  }  // namespace

  void start() {
    auto &shared = state();
    if (supported() && !shared.server.joinable()) {
      shared.server = std::jthread {run};
    }
  }

  void stop() {
    auto &shared = state();
    if (shared.server.joinable()) {
      shared.server.request_stop();
      shared.server.join();
    }
  }

  bool supported() {
    static const bool available = system_supported();
    return available && config::audio.stream_camera;
  }

  void add_session(const void *session, const crypto::aes_t &key) {
    auto credentials = derive(key);
    auto &shared = state();
    std::lock_guard lock {shared.mutex};
    shared.sessions.insert_or_assign(session, std::move(credentials));
  }

  void remove_session(const void *session) {
    auto &shared = state();
    std::lock_guard lock {shared.mutex};
    shared.sessions.erase(session);
  }

}  // namespace client_camera
