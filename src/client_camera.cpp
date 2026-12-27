/**
 * @file src/client_camera.cpp
 * @brief Client camera reception.
 */
#include "client_camera.h"

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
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

  #include <objbase.h>
#endif

using namespace std::literals;
using boost::asio::ip::tcp;

namespace client_camera {
  namespace {
    constexpr auto GREETING_TIMEOUT = 3s;
    constexpr auto MESSAGE_TIMEOUT = 10s;
    constexpr auto DEMAND_INTERVAL = 2s;
    constexpr std::size_t MAX_CONNECTIONS = 4;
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

    struct library_t {
      client_camera_open_fn open;
      client_camera_submit_fn submit;
      client_camera_in_use_fn in_use;
      client_camera_close_fn close;
    };

    const library_t *load_library() {
      // Never unloaded: Windows may still be using its class factory.
      static const auto library = []() -> std::optional<library_t> {
        const auto module = LoadLibraryExW(library_path().c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) {
          BOOST_LOG(warning) << "Client camera: couldn't load the camera library: "sv << GetLastError();
          return std::nullopt;
        }
        const auto find = [module](const char *name) {
          return reinterpret_cast<void *>(GetProcAddress(module, name));
        };
        library_t found {
          reinterpret_cast<client_camera_open_fn>(find("client_camera_open")),
          reinterpret_cast<client_camera_submit_fn>(find("client_camera_submit")),
          reinterpret_cast<client_camera_in_use_fn>(find("client_camera_in_use")),
          reinterpret_cast<client_camera_close_fn>(find("client_camera_close")),
        };
        if (!found.open || !found.submit || !found.in_use || !found.close) {
          BOOST_LOG(warning) << "Client camera: the camera library is incompatible"sv;
          return std::nullopt;
        }
        return found;
      }();
      return library ? &*library : nullptr;
    }

    /**
     * @brief The camera library needs COM on every thread that calls it.
     */
    class com_t {
    public:
      com_t():
          initialized_ {SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))} {
      }

      ~com_t() {
        if (initialized_) {
          CoUninitialize();
        }
      }

      com_t(const com_t &) = delete;
      com_t &operator=(const com_t &) = delete;

    private:
      bool initialized_;
    };

    /**
     * @brief The virtual webcams, one per camera of the client.
     */
    class webcams_t {
    public:
      ~webcams_t() {
        for (const auto camera : cameras_) {
          if (camera) {
            load_library()->close(camera);
          }
        }
      }

      /**
       * @brief Creates missing webcams. They then stay, black between uses, so that applications keep them selected.
       * @return The requested cameras that are available.
       */
      std::uint32_t open(std::uint32_t wanted) {
        const auto library = load_library();
        if (!library) {
          return 0;
        }
        const bool french = config::sunshine.locale == "fr";
        const std::array<const wchar_t *, protocol::CAMERAS> names {french ? L"Artemis avant" : L"Artemis Front", french ? L"Artemis arri\u00e8re" : L"Artemis Back"};
        std::lock_guard lock {mutex_};
        std::uint32_t available = 0;
        for (std::uint32_t index = 0; index < protocol::CAMERAS; ++index) {
          if (!(wanted & 1U << index)) {
            continue;
          }
          if (!cameras_[index]) {
            const auto status = library->open(0, index, names[index], &cameras_[index]);
            if (FAILED(status)) {
              cameras_[index] = nullptr;
              BOOST_LOG(warning) << "Client camera: Windows refused virtual camera "sv << index << ": 0x"sv << util::hex(status).to_string_view();
              continue;
            }
            BOOST_LOG(info) << "Client camera: applications can use ["sv << platf::to_utf8(names[index]) << ']';
          }
          available |= 1U << index;
        }
        return available;
      }

      std::uint32_t in_use() {
        std::lock_guard lock {mutex_};
        std::uint32_t used = 0;
        for (std::uint32_t index = 0; index < protocol::CAMERAS; ++index) {
          if (cameras_[index] && load_library()->in_use(cameras_[index])) {
            used |= 1U << index;
          }
        }
        return used;
      }

      void show(const protocol::frame_t &frame) {
        std::lock_guard lock {mutex_};
        const auto camera = cameras_[frame.camera];
        if (!camera) {
          return;
        }
        const auto status = load_library()->submit(camera, reinterpret_cast<const std::uint8_t *>(frame.h264.data()), static_cast<std::uint32_t>(frame.h264.size()), frame.rotation);
        if (FAILED(status)) {
          BOOST_LOG(debug) << "Client camera: couldn't decode a frame: 0x"sv << util::hex(status).to_string_view();
        }
      }

    private:
      std::mutex mutex_;
      std::array<client_camera_t *, protocol::CAMERAS> cameras_ {};
    };

    bool system_supported() {
      // Virtual cameras appeared with Windows 11 (build 22000).
      std::error_code ignored;
      return platf::is_windows_11_or_later() && std::filesystem::exists(library_path(), ignored);
    }
#else
    struct com_t {
      com_t() {
      }
    };

    class webcams_t {
    public:
      std::uint32_t open([[maybe_unused]] std::uint32_t wanted) {
        return 0;
      }

      std::uint32_t in_use() {
        return 0;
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
      connection_t(std::unique_ptr<boost::asio::io_context> context, tcp::socket socket, std::stop_token stop):
          owned_context_ {std::move(context)},
          context_ {*owned_context_},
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
        bool interrupted = !alive();
        while (!done) {
          if (!interrupted) {
            context_.restart();
            context_.run_one_for(POLL_INTERVAL);
          }
          if (!done && (interrupted || stop_.stop_requested() || std::chrono::steady_clock::now() >= deadline || !alive())) {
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

      bool write(const void *data, std::size_t size) {
        boost::system::error_code ec;
        boost::asio::write(socket_, boost::asio::buffer(data, size), ec);
        return !ec;
      }

    private:
      std::unique_ptr<boost::asio::io_context> owned_context_;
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

    /**
     * @brief Tells the client which cameras applications are using, so that it films only then.
     */
    class demand_t {
    public:
      demand_t(connection_t &connection, webcams_t &webcams, const crypto::aes_t &key, const protocol::nonce_t &nonce, std::uint32_t cameras):
          connection_ {connection},
          webcams_ {webcams},
          cipher_ {key, false},
          nonce_ {nonce},
          cameras_ {cameras} {
      }

      bool update() {
        const auto now = std::chrono::steady_clock::now();
        const auto used = webcams_.in_use() & cameras_;
        if (used == sent_ && now - sent_at_ < DEMAND_INTERVAL) {
          return true;
        }
        if (used != sent_.value_or(0)) {
          BOOST_LOG(info) << "Client camera: in use by applications: front="sv << !!(used & 1) << " back="sv << !!(used & 2);
        }
        sent_ = used;
        sent_at_ = now;

        const auto plaintext = protocol::make_demand(used);
        const auto iv_bytes = protocol::make_iv(nonce_, protocol::direction_e::host_to_client, counter_++);
        crypto::aes_t iv {iv_bytes.begin(), iv_bytes.end()};
        std::array<std::uint8_t, 4 + protocol::TAG_SIZE + crypto::cipher::round_to_pkcs7_padded(protocol::FRAME_HEADER_SIZE)> message {};
        if (cipher_.encrypt({plaintext.data(), plaintext.size()}, message.data() + 4, &iv) < 0) {
          return false;
        }
        constexpr auto size = protocol::TAG_SIZE + protocol::FRAME_HEADER_SIZE;
        message[3] = static_cast<std::uint8_t>(size);
        return connection_.write(message.data(), 4 + size);
      }

    private:
      connection_t &connection_;
      webcams_t &webcams_;
      crypto::cipher::gcm_t cipher_;
      protocol::nonce_t nonce_;
      std::uint32_t cameras_;
      std::uint32_t counter_ {0};
      std::optional<std::uint32_t> sent_;
      std::chrono::steady_clock::time_point sent_at_ {};
    };

    void serve(connection_t &connection, webcams_t &webcams, std::atomic<std::uint64_t> &newest) {
      const auto answer = [&connection](std::uint8_t accepted) {
        return connection.write(&accepted, 1);
      };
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
        answer(0);
        return;
      }
      // Refusing lets the client tell its user.
      const auto cameras = webcams.open(greeting->cameras);
      if (!cameras) {
        answer(0);
        return;
      }
      if (!answer(1)) {
        return;
      }
      // The webcams show one client: the last one that connected.
      const auto number = ++newest;
      BOOST_LOG(info) << "Client camera: connected"sv;

      demand_t demand {connection, webcams, key, greeting->nonce, cameras};
      const auto alive = [&, session, id = greeting->id] {
        return newest == number && is_connected(session, id) && demand.update();
      };
      crypto::cipher::gcm_t cipher {key, false};
      std::vector<char> message;
      std::vector<std::uint8_t> plaintext;
      for (std::uint32_t counter = 0;; ++counter) {
        std::array<std::uint8_t, 4> size_bytes;
        if (!connection.read(size_bytes.data(), size_bytes.size(), MESSAGE_TIMEOUT, alive)) {
          break;
        }
        const auto size = protocol::parse_size(size_bytes);
        if (!size) {
          BOOST_LOG(warning) << "Client camera: invalid message size"sv;
          break;
        }
        message.resize(*size);
        if (!connection.read(message.data(), message.size(), MESSAGE_TIMEOUT, alive)) {
          break;
        }
        const auto iv_bytes = protocol::make_iv(greeting->nonce, protocol::direction_e::client_to_host, counter);
        crypto::aes_t iv {iv_bytes.begin(), iv_bytes.end()};
        if (cipher.decrypt({message.data(), message.size()}, plaintext, &iv)) {
          BOOST_LOG(warning) << "Client camera: couldn't decrypt a message"sv;
          break;
        }
        const std::string_view content {reinterpret_cast<const char *>(plaintext.data()), plaintext.size()};
        if (const auto frame = protocol::parse_frame(content)) {
          webcams.show(*frame);
        } else if (!protocol::is_alive(content)) {
          BOOST_LOG(warning) << "Client camera: invalid message"sv;
          break;
        }
        if (counter == std::numeric_limits<std::uint32_t>::max()) {
          break;
        }
      }
      BOOST_LOG(info) << "Client camera: disconnected"sv;
    }

    struct worker_t {
      std::atomic<bool> done {false};
      std::jthread thread;  // Last, so that it ends before the flag goes away.
    };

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

      const com_t com;
      webcams_t webcams;
      std::atomic<std::uint64_t> newest {0};
      std::list<worker_t> workers;
      while (!stop.stop_requested()) {
        auto client_context = std::make_unique<boost::asio::io_context>();
        tcp::socket socket {*client_context};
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
        workers.remove_if([](const worker_t &worker) {
          return worker.done.load();
        });
        if (workers.size() >= MAX_CONNECTIONS) {
          continue;
        }
        auto &worker = workers.emplace_back();
        worker.thread = std::jthread {[&worker, &webcams, &newest, client_context = std::move(client_context), socket = std::move(socket)](const std::stop_token &worker_stop) mutable {
          platf::set_thread_name("client_camera");
          const com_t worker_com;
          try {
            connection_t connection {std::move(client_context), std::move(socket), worker_stop};
            serve(connection, webcams, newest);
          } catch (const std::exception &error) {
            BOOST_LOG(warning) << "Client camera: "sv << error.what();
          }
          worker.done = true;
        }};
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
