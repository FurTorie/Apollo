/**
 * @file src/platform/windows/client_microphone.cpp
 * @brief Virtual microphone endpoint used to expose the client microphone.
 * @details Audio rendered to the "Steam Streaming Microphone" playback endpoint
 * appears on its recording endpoint. The driver is WHQL-signed and ships with
 * Steam, so it is installed on demand. VB-CABLE works the same way and is used
 * when Steam's driver is not available.
 */

// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// platform includes
#include <WinSock2.h>
#include <Audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <newdev.h>
#include <propsys.h>

// local includes
#include "src/logging.h"
#include "src/platform/audio.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"

// Must be the last included file
// clang-format off
#include "PolicyConfig.h"
// clang-format on

using namespace std::literals;

namespace platf {
  namespace {
    constexpr DWORD SAMPLE_RATE = 48000;
    constexpr UINT32 TARGET_FRAMES = SAMPLE_RATE / 50;  // Keep 20 ms queued in WASAPI.
    constexpr REFERENCE_TIME BUFFER_DURATION = 40 * 10000;  // 40 ms in 100 ns units
    constexpr auto STEAM_INTERFACE = L"Steam Streaming Microphone"sv;
    constexpr auto VB_CABLE_INTERFACE = L"VB-Audio Virtual Cable"sv;
    constexpr std::array ROLES {eConsole, eMultimedia, eCommunications};

    constexpr PROPERTYKEY KEY_ENDPOINT_NAME {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    constexpr PROPERTYKEY KEY_INTERFACE_NAME {{0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}}, 2};

    std::atomic_bool available {false};

    template<class T>
    struct com_release_t {
      void operator()(T *object) const {
        object->Release();
      }
    };

    template<class T>
    using com_t = std::unique_ptr<T, com_release_t<T>>;

    class com_scope_t {
    public:
      com_scope_t():
          status_ {CoInitializeEx(nullptr, COINIT_MULTITHREADED | COINIT_SPEED_OVER_MEMORY)} {
      }

      ~com_scope_t() {
        if (SUCCEEDED(status_)) {
          CoUninitialize();
        }
      }

      com_scope_t(const com_scope_t &) = delete;
      com_scope_t &operator=(const com_scope_t &) = delete;

    private:
      HRESULT status_;
    };

    constexpr PROPERTYKEY KEY_DEVICE_FORMAT {{0xf19f064d, 0x082c, 0x4e27, {0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c}}, 0};

    struct endpoint_t {
      std::wstring id;
      std::wstring name;  ///< Localized, e.g. "Microphone (Steam Streaming Microphone)".
      std::wstring interface_name;  ///< Not localized; shared by both directions of a cable.
      DWORD state {0};
    };

    using role_ids_t = std::array<std::wstring, ROLES.size()>;

    std::string hex(HRESULT status) {
      return "0x" + std::string {util::hex(status).to_string_view()};
    }

    std::wstring lower(std::wstring_view text) {
      std::wstring result {text};
      std::transform(result.begin(), result.end(), result.begin(), [](wchar_t value) {
        return static_cast<wchar_t>(std::towlower(value));
      });
      return result;
    }

    com_t<IMMDeviceEnumerator> make_enumerator() {
      IMMDeviceEnumerator *raw = nullptr;
      const auto status = CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, reinterpret_cast<void **>(&raw));
      if (FAILED(status)) {
        BOOST_LOG(error) << "Client microphone: couldn't create the device enumerator: "sv << hex(status);
        return nullptr;
      }
      return com_t<IMMDeviceEnumerator> {raw};
    }

    com_t<IPolicyConfig> make_policy() {
      IPolicyConfig *raw = nullptr;
      const auto status = CoCreateInstance(CLSID_CPolicyConfigClient, nullptr, CLSCTX_ALL, IID_IPolicyConfig, reinterpret_cast<void **>(&raw));
      if (FAILED(status)) {
        BOOST_LOG(error) << "Client microphone: couldn't create the audio policy: "sv << hex(status);
        return nullptr;
      }
      return com_t<IPolicyConfig> {raw};
    }

    std::wstring device_id(IMMDevice &device) {
      LPWSTR raw = nullptr;
      if (FAILED(device.GetId(&raw)) || !raw) {
        return {};
      }
      std::wstring result {raw};
      CoTaskMemFree(raw);
      return result;
    }

    std::wstring read_string(IPropertyStore &store, const PROPERTYKEY &key) {
      PROPVARIANT value;
      PropVariantInit(&value);
      std::wstring result;
      if (SUCCEEDED(store.GetValue(key, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
        result = value.pwszVal;
      }
      PropVariantClear(&value);
      return result;
    }

    std::vector<endpoint_t> list_endpoints(IMMDeviceEnumerator &enumerator, EDataFlow flow) {
      // NOTPRESENT endpoints are remnants of removed drivers and can't be revived.
      IMMDeviceCollection *raw_collection = nullptr;
      if (FAILED(enumerator.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE | DEVICE_STATE_DISABLED | DEVICE_STATE_UNPLUGGED, &raw_collection))) {
        return {};
      }
      com_t<IMMDeviceCollection> collection {raw_collection};

      UINT count = 0;
      collection->GetCount(&count);
      std::vector<endpoint_t> result;
      for (UINT x = 0; x < count; ++x) {
        IMMDevice *raw_device = nullptr;
        if (FAILED(collection->Item(x, &raw_device))) {
          continue;
        }
        com_t<IMMDevice> device {raw_device};
        IPropertyStore *raw_store = nullptr;
        if (FAILED(device->OpenPropertyStore(STGM_READ, &raw_store))) {
          continue;
        }
        com_t<IPropertyStore> store {raw_store};

        endpoint_t endpoint;
        endpoint.id = device_id(*device);
        endpoint.name = read_string(*store, KEY_ENDPOINT_NAME);
        endpoint.interface_name = read_string(*store, KEY_INTERFACE_NAME);
        device->GetState(&endpoint.state);
        if (!endpoint.id.empty()) {
          result.push_back(std::move(endpoint));
        }
      }
      return result;
    }

    /**
     * @brief Find an endpoint by interface or display name, preferring an active one.
     */
    std::optional<endpoint_t> find_endpoint(IMMDeviceEnumerator &enumerator, EDataFlow flow, std::wstring_view name) {
      const auto needle = lower(name);
      std::optional<endpoint_t> inactive;
      for (auto &endpoint : list_endpoints(enumerator, flow)) {
        if (lower(endpoint.interface_name) != needle && lower(endpoint.name) != needle && endpoint.id != name) {
          continue;
        }
        if (endpoint.state == DEVICE_STATE_ACTIVE) {
          return endpoint;
        }
        if (!inactive) {
          inactive = std::move(endpoint);
        }
      }
      return inactive;
    }

    std::optional<endpoint_t> find_sink(IMMDeviceEnumerator &enumerator, const std::string &requested) {
      if (!requested.empty()) {
        auto endpoint = find_endpoint(enumerator, eRender, utf_utils::from_utf8(requested));
        if (endpoint) {
          return endpoint;
        }
        BOOST_LOG(warning) << "Client microphone: mic_sink ["sv << requested << "] was not found, detecting one instead"sv;
      }
      auto endpoint = find_endpoint(enumerator, eRender, STEAM_INTERFACE);
      if (!endpoint) {
        endpoint = find_endpoint(enumerator, eRender, VB_CABLE_INTERFACE);
      }
      return endpoint;
    }

    std::wstring default_id(IMMDeviceEnumerator &enumerator, EDataFlow flow, ERole role) {
      IMMDevice *raw = nullptr;
      if (FAILED(enumerator.GetDefaultAudioEndpoint(flow, role, &raw)) || !raw) {
        return {};
      }
      com_t<IMMDevice> device {raw};
      return device_id(*device);
    }

    role_ids_t default_ids(IMMDeviceEnumerator &enumerator, EDataFlow flow) {
      role_ids_t result;
      for (std::size_t x = 0; x < ROLES.size(); ++x) {
        result[x] = default_id(enumerator, flow, ROLES[x]);
      }
      return result;
    }

    /**
     * @brief Move roles that still point at `from` back to their saved endpoint.
     * @details A role the user has changed in the meantime is left alone.
     * @return `true` if nothing is left to restore.
     */
    bool restore_roles(IMMDeviceEnumerator &enumerator, IPolicyConfig &policy, EDataFlow flow, const std::wstring &from, const role_ids_t &saved) {
      bool complete = true;
      for (std::size_t x = 0; x < ROLES.size(); ++x) {
        if (saved[x].empty() || saved[x] == from || default_id(enumerator, flow, ROLES[x]) != from) {
          continue;
        }
        const auto status = policy.SetDefaultEndpoint(saved[x].c_str(), ROLES[x]);
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Client microphone: couldn't restore a default audio device: "sv << hex(status);
          complete = false;
        }
      }
      return complete;
    }

    std::filesystem::path recovery_file() {
      return platf::appdata() / "client_microphone_defaults.txt";
    }

    /**
     * @brief Record the user's default microphones before replacing them, so a
     * crash can't leave the virtual one selected.
     */
    bool write_recovery(const std::wstring &virtual_id, const role_ids_t &saved) {
      std::ofstream file {recovery_file(), std::ios::trunc};
      file << utf_utils::to_utf8(virtual_id) << '\n';
      for (const auto &id : saved) {
        file << utf_utils::to_utf8(id) << '\n';
      }
      file.close();
      return !file.fail();
    }

    void clear_recovery() {
      std::error_code ignored;
      std::filesystem::remove(recovery_file(), ignored);
    }

    void recover_defaults(IMMDeviceEnumerator &enumerator) {
      std::ifstream file {recovery_file()};
      if (!file) {
        return;
      }
      std::string line;
      std::getline(file, line);
      const auto virtual_id = utf_utils::from_utf8(line);
      role_ids_t saved;
      for (auto &id : saved) {
        line.clear();
        std::getline(file, line);
        id = utf_utils::from_utf8(line);
      }
      file.close();

      auto policy = make_policy();
      if (policy && restore_roles(enumerator, *policy, eCapture, virtual_id, saved)) {
        BOOST_LOG(info) << "Client microphone: restored the default microphone after an interrupted session"sv;
        clear_recovery();
      }
    }

    std::filesystem::path steam_driver_path() {
      std::array<wchar_t, MAX_PATH> path {};
      const auto length = ExpandEnvironmentStringsW(
        L"%CommonProgramFiles(x86)%\\Steam\\drivers\\Windows10\\x64\\SteamStreamingMicrophone.inf",
        path.data(),
        static_cast<DWORD>(path.size())
      );
      if (length == 0 || length > path.size()) {
        return {};
      }
      return path.data();
    }

    /**
     * @brief Install Steam's signed virtual microphone driver.
     * @details Windows tends to select a new endpoint as default for playback,
     * recording or both. Every role is put back where it was.
     */
    bool install_steam_driver(IMMDeviceEnumerator &enumerator) {
#if defined(__x86_64__) || defined(_M_AMD64)
      const auto driver = steam_driver_path();
      std::error_code ignored;
      if (driver.empty() || !std::filesystem::exists(driver, ignored)) {
        BOOST_LOG(info) << "Client microphone: no virtual microphone found. Install Steam (or VB-CABLE) to use the client's microphone."sv;
        return false;
      }

      // MinGW's libnewdev.a lacks DiInstallDriverW(), so resolve it at runtime.
      const auto newdev = LoadLibraryExW(L"newdev.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!newdev) {
        return false;
      }
      auto unload = util::fail_guard([newdev]() {
        FreeLibrary(newdev);
      });
      const auto install = reinterpret_cast<decltype(DiInstallDriverW) *>(reinterpret_cast<void *>(GetProcAddress(newdev, "DiInstallDriverW")));
      if (!install) {
        return false;
      }

      const auto render_before = default_ids(enumerator, eRender);
      const auto capture_before = default_ids(enumerator, eCapture);
      if (!install(nullptr, driver.c_str(), 0, nullptr)) {
        const auto error_code = GetLastError();
        if (error_code == ERROR_ACCESS_DENIED) {
          BOOST_LOG(warning) << "Client microphone: administrator rights are needed once to install the Steam Streaming Microphone"sv;
        } else {
          BOOST_LOG(warning) << "Client microphone: couldn't install the Steam Streaming Microphone: "sv << error_code;
        }
        return false;
      }
      BOOST_LOG(info) << "Client microphone: installed the Steam Streaming Microphone"sv;

      // Endpoints appear, and become default, asynchronously. Keep watching for
      // a moment after they show up.
      auto policy = make_policy();
      int settled = 0;
      for (int attempt = 0; attempt < 50 && settled < 15; ++attempt) {
        std::this_thread::sleep_for(200ms);
        const auto render = find_endpoint(enumerator, eRender, STEAM_INTERFACE);
        const auto capture = find_endpoint(enumerator, eCapture, STEAM_INTERFACE);
        if (!render || !capture) {
          continue;
        }
        ++settled;
        if (policy) {
          restore_roles(enumerator, *policy, eRender, render->id, render_before);
          restore_roles(enumerator, *policy, eCapture, capture->id, capture_before);
        }
      }
      return settled > 0;
#else
      (void) enumerator;
      return false;
#endif
    }

    WAVEFORMATEXTENSIBLE stereo_format(const GUID &subtype) {
      WAVEFORMATEXTENSIBLE format {};
      format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
      format.Format.nChannels = 2;
      format.Format.nSamplesPerSec = SAMPLE_RATE;
      format.Format.wBitsPerSample = 32;
      format.Format.nBlockAlign = 8;
      format.Format.nAvgBytesPerSec = SAMPLE_RATE * 8;
      format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
      format.Samples.wValidBitsPerSample = 32;
      format.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
      format.SubFormat = subtype;
      return format;
    }

    bool activate_endpoint(IMMDeviceEnumerator &enumerator, IPolicyConfig &policy, EDataFlow flow, const endpoint_t &endpoint) {
      if (endpoint.state == DEVICE_STATE_ACTIVE) {
        return true;
      }
      BOOST_LOG(info) << "Client microphone: enabling ["sv << utf_utils::to_utf8(endpoint.name) << ']';
      if (FAILED(policy.SetEndpointVisibility(endpoint.id.c_str(), TRUE))) {
        return false;
      }
      for (int attempt = 0; attempt < 20; ++attempt) {
        for (const auto &candidate : list_endpoints(enumerator, flow)) {
          if (candidate.id == endpoint.id && candidate.state == DEVICE_STATE_ACTIVE) {
            return true;
          }
        }
        std::this_thread::sleep_for(100ms);
      }
      return false;
    }

    /**
     * @brief Make both sides of Steam's driver use the same format.
     * @details The driver copies raw bytes from playback to recording without
     * converting them. Its defaults differ (48 kHz stereo against 44.1 kHz mono),
     * which slows voices down more than twice.
     */
    void align_format(IMMDeviceEnumerator &enumerator, IPolicyConfig &policy, const endpoint_t &endpoint) {
      const auto wanted = stereo_format(KSDATAFORMAT_SUBTYPE_PCM);

      IMMDevice *raw_device = nullptr;
      if (SUCCEEDED(enumerator.GetDevice(endpoint.id.c_str(), &raw_device))) {
        com_t<IMMDevice> device {raw_device};
        IPropertyStore *raw_store = nullptr;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &raw_store))) {
          com_t<IPropertyStore> store {raw_store};
          PROPVARIANT value;
          PropVariantInit(&value);
          const bool same = SUCCEEDED(store->GetValue(KEY_DEVICE_FORMAT, &value)) && value.vt == VT_BLOB &&
                            value.blob.cbSize == sizeof(wanted) && std::memcmp(value.blob.pBlobData, &wanted, sizeof(wanted)) == 0;
          PropVariantClear(&value);
          if (same) {
            return;
          }
        }
      }

      auto format = wanted;
      WAVEFORMATEXTENSIBLE previous {};
      const auto status = policy.SetDeviceFormat(endpoint.id.c_str(), &format.Format, &previous.Format);
      if (FAILED(status)) {
        BOOST_LOG(warning) << "Client microphone: couldn't set the format of ["sv << utf_utils::to_utf8(endpoint.name) << "]: "sv << hex(status);
      }
    }

    class wasapi_microphone_t: public client_microphone_sink_t {
    public:
      ~wasapi_microphone_t() override {
        if (client_) {
          client_->Stop();
        }
        if (selected_ && restore_roles(*enumerator_, *policy_, eCapture, capture_id_, previous_)) {
          clear_recovery();
        }
        if (mmcss_) {
          AvRevertMmThreadCharacteristics(mmcss_);
        }
        renderer_.reset();
        client_.reset();
        if (event_) {
          CloseHandle(event_);
        }
      }

      bool open(const std::string &requested, bool set_default) {
        enumerator_ = make_enumerator();
        policy_ = make_policy();
        if (!enumerator_ || !policy_) {
          return false;
        }

        const auto sink = find_sink(*enumerator_, requested);
        if (!sink || !activate_endpoint(*enumerator_, *policy_, eRender, *sink)) {
          BOOST_LOG(warning) << "Client microphone: no usable virtual microphone on this PC"sv;
          return false;
        }
        const auto capture = find_endpoint(*enumerator_, eCapture, sink->interface_name);
        if (capture) {
          activate_endpoint(*enumerator_, *policy_, eCapture, *capture);
        }

        if (sink->interface_name == STEAM_INTERFACE) {
          align_format(*enumerator_, *policy_, *sink);
          if (capture) {
            align_format(*enumerator_, *policy_, *capture);
          }
        }

        const auto status = initialize(sink->id);
        if (FAILED(status)) {
          BOOST_LOG(warning) << "Client microphone: couldn't open ["sv << utf_utils::to_utf8(sink->name) << "]: "sv << hex(status);
          return false;
        }

        DWORD task_index = 0;
        mmcss_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        if (set_default && capture) {
          select_default(capture->id);
        }
        BOOST_LOG(info) << "Client microphone: ready, applications can use ["sv
                        << utf_utils::to_utf8(capture ? capture->name : sink->name) << ']';
        return true;
      }

      bool render(const pull_t &pull) override {
        // The event stops firing when the device disappears; the status calls
        // below then report it.
        WaitForSingleObject(event_, 100);

        UINT32 padding = 0;
        if (FAILED(client_->GetCurrentPadding(&padding))) {
          return false;
        }
        const auto target = std::min(TARGET_FRAMES, buffer_frames_);
        if (padding >= target) {
          return true;
        }
        const auto frames = target - padding;
        BYTE *data = nullptr;
        if (FAILED(renderer_->GetBuffer(frames, &data))) {
          return false;
        }

        mono_.resize(frames);
        pull(mono_.data(), frames);
        auto *output = reinterpret_cast<float *>(data);
        for (const auto sample : mono_) {
          const auto value = std::clamp(sample, -1.0f, 1.0f);
          *output++ = value;
          *output++ = value;
        }
        return SUCCEEDED(renderer_->ReleaseBuffer(frames, 0));
      }

    private:
      HRESULT initialize(const std::wstring &id) {
        renderer_.reset();
        client_.reset();

        IMMDevice *raw_device = nullptr;
        auto status = enumerator_->GetDevice(id.c_str(), &raw_device);
        if (FAILED(status)) {
          return status;
        }
        com_t<IMMDevice> device {raw_device};

        IAudioClient *raw_client = nullptr;
        status = device->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&raw_client));
        if (FAILED(status)) {
          return status;
        }
        client_.reset(raw_client);

        // Let Windows convert to whatever format the endpoint is configured for.
        const auto format = stereo_format(KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        status = client_->Initialize(
          AUDCLNT_SHAREMODE_SHARED,
          AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
          BUFFER_DURATION,
          0,
          &format.Format,
          nullptr
        );
        if (FAILED(status)) {
          return status;
        }
        status = client_->GetBufferSize(&buffer_frames_);
        if (FAILED(status)) {
          return status;
        }

        IAudioRenderClient *raw_renderer = nullptr;
        status = client_->GetService(IID_IAudioRenderClient, reinterpret_cast<void **>(&raw_renderer));
        if (FAILED(status)) {
          return status;
        }
        renderer_.reset(raw_renderer);

        if (!event_) {
          event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        if (!event_) {
          return HRESULT_FROM_WIN32(GetLastError());
        }
        status = client_->SetEventHandle(event_);
        return FAILED(status) ? status : client_->Start();
      }

      void select_default(const std::wstring &capture_id) {
        capture_id_ = capture_id;
        previous_ = default_ids(*enumerator_, eCapture);
        if (std::all_of(previous_.begin(), previous_.end(), [&](const auto &id) {
              return id == capture_id;
            })) {
          return;
        }
        if (!write_recovery(capture_id, previous_)) {
          BOOST_LOG(warning) << "Client microphone: couldn't save the default microphone, leaving it unchanged"sv;
          return;
        }
        selected_ = true;
        for (const auto role : ROLES) {
          const auto status = policy_->SetDefaultEndpoint(capture_id.c_str(), role);
          if (FAILED(status)) {
            BOOST_LOG(warning) << "Client microphone: couldn't select the virtual microphone: "sv << hex(status);
          }
        }
      }

      com_scope_t com_;  // Must outlive every interface below.
      com_t<IMMDeviceEnumerator> enumerator_;
      com_t<IPolicyConfig> policy_;
      com_t<IAudioClient> client_;
      com_t<IAudioRenderClient> renderer_;
      HANDLE event_ {nullptr};
      HANDLE mmcss_ {nullptr};
      UINT32 buffer_frames_ {0};
      std::vector<float> mono_;
      std::wstring capture_id_;
      role_ids_t previous_;
      bool selected_ {false};
    };
  }  // namespace

  void restore_client_microphone_defaults() {
    com_scope_t com;
    if (const auto enumerator = make_enumerator()) {
      recover_defaults(*enumerator);
    }
  }

  void prepare_client_microphone(const std::string &sink, bool install_driver) {
    com_scope_t com;
    const auto enumerator = make_enumerator();
    if (!enumerator) {
      return;
    }
    recover_defaults(*enumerator);
    bool found = find_sink(*enumerator, sink).has_value();
    if (!found && install_driver) {
      found = install_steam_driver(*enumerator);
    }
    available.store(found, std::memory_order_relaxed);
  }

  bool client_microphone_available() {
    return available.load(std::memory_order_relaxed);
  }

  std::unique_ptr<client_microphone_sink_t> open_client_microphone(const std::string &sink, bool set_default) {
    auto microphone = std::make_unique<wasapi_microphone_t>();
    if (!microphone->open(sink, set_default)) {
      return nullptr;
    }
    return microphone;
  }
}  // namespace platf
