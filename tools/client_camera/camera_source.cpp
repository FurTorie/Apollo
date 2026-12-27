// Media Foundation source behind the Windows 11 virtual camera.
#include "camera_shared.h"

#include <initguid.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl.h>

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

using namespace Microsoft::WRL;

#define RETURN_IF_FAILED(expression) \
  do { \
    const HRESULT hr_ = (expression); \
    if (FAILED(hr_)) { \
      return hr_; \
    } \
  } while (0)

namespace {
  HMODULE module_handle;
  constexpr LONGLONG FRAME_DURATION = 10'000'000 / camera::FPS;

  HRESULT make_media_type(IMFMediaType **out) {
    ComPtr<IMFMediaType> type;
    RETURN_IF_FAILED(MFCreateMediaType(&type));
    RETURN_IF_FAILED(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    RETURN_IF_FAILED(type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_SAMPLE_SIZE, camera::FRAME_SIZE));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_DEFAULT_STRIDE, camera::WIDTH));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_AVG_BITRATE, camera::FRAME_SIZE * 8 * camera::FPS));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
    RETURN_IF_FAILED(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
    RETURN_IF_FAILED(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, camera::WIDTH, camera::HEIGHT));
    RETURN_IF_FAILED(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, camera::FPS, 1));
    RETURN_IF_FAILED(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    return type.CopyTo(out);
  }

  // Latest frame from the host, or black when it isn't sending any.
  class frame_reader_t {
  public:
    ~frame_reader_t() {
      close();
    }

    void select(std::uint32_t index) {
      index_ = index;
    }

    // Tells the host that an application is watching. The mapping isn't kept open, so
    // that a restarted host can create it again.
    void report_use() {
      const auto now = GetTickCount64();
      if (now - reported_at_ < camera::USAGE_INTERVAL_MS) {
        return;
      }
      reported_at_ = now;
      for (const auto name : {camera::CAMERAS[index_].usage_name, camera::CAMERAS[index_].local_usage_name}) {
        const auto mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
        if (!mapping) {
          continue;
        }
        if (const auto usage = static_cast<camera::usage_t *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(camera::usage_t)))) {
          InterlockedExchange64(&usage->used_at_ms, static_cast<LONG64>(now));
          UnmapViewOfFile(usage);
        }
        CloseHandle(mapping);
        return;
      }
    }

    void read(std::uint8_t *output) {
      if (!shared_) {
        open();
      }
      if (shared_ && copy(output)) {
        return;
      }
      if (shared_) {
        // The host may have restarted with a new mapping.
        close();
      }
      std::memset(output, 16, camera::WIDTH * camera::HEIGHT);
      std::memset(output + camera::WIDTH * camera::HEIGHT, 128, camera::FRAME_SIZE - camera::WIDTH * camera::HEIGHT);
    }

  private:
    bool copy(std::uint8_t *output) {
      for (int attempt = 0; attempt < 3; ++attempt) {
        const auto frame = shared_->published;
        if (frame <= 0 || GetTickCount64() - static_cast<ULONGLONG>(shared_->published_at_ms) > 2000) {
          return false;
        }
        MemoryBarrier();
        std::memcpy(output, shared_->frames[(frame - 1) % camera::SLOTS], camera::FRAME_SIZE);
        MemoryBarrier();
        // The slot is rewritten only once SLOTS - 1 newer frames were published.
        if (shared_->published - frame < camera::SLOTS - 1) {
          return true;
        }
      }
      return false;
    }

    void open() {
      for (const auto name : {camera::CAMERAS[index_].frames_name, camera::CAMERAS[index_].local_frames_name}) {
        mapping_ = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
        if (!mapping_) {
          continue;
        }
        shared_ = static_cast<const camera::shared_t *>(MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, sizeof(camera::shared_t)));
        if (shared_ && shared_->magic == camera::MAGIC && shared_->frame_size == camera::FRAME_SIZE) {
          return;
        }
        close();
      }
    }

    void close() {
      if (shared_) {
        UnmapViewOfFile(shared_);
        shared_ = nullptr;
      }
      if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
      }
    }

    std::uint32_t index_ {0};
    ULONGLONG reported_at_ {0};
    HANDLE mapping_ {nullptr};
    const camera::shared_t *shared_ {nullptr};
  };

  class source_t;

  class stream_t: public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator>, IKsControl> {
  public:
    HRESULT RuntimeClassInitialize(IMFMediaSource *source, std::uint32_t index) {
      reader_.select(index);
      source_ = source;
      RETURN_IF_FAILED(MFCreateEventQueue(&queue_));
      ComPtr<IMFMediaType> type;
      RETURN_IF_FAILED(make_media_type(&type));
      IMFMediaType *types[] {type.Get()};
      RETURN_IF_FAILED(MFCreateStreamDescriptor(0, ARRAYSIZE(types), types, &descriptor_));
      ComPtr<IMFMediaTypeHandler> handler;
      RETURN_IF_FAILED(descriptor_->GetMediaTypeHandler(&handler));
      RETURN_IF_FAILED(handler->SetCurrentMediaType(type.Get()));
      RETURN_IF_FAILED(MFCreateAttributes(&attributes_, 4));
      set_attributes(attributes_.Get());
      set_attributes(descriptor_.Get());
      return S_OK;
    }

    HRESULT start() {
      {
        std::lock_guard lock {mutex_};
        if (shutdown_) {
          return MF_E_SHUTDOWN;
        }
        state_ = MF_STREAM_STATE_RUNNING;
        next_frame_ = 0;
        if (!worker_.joinable()) {
          worker_ = std::thread {[this] {
            run();
          }};
        }
      }
      return queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, nullptr);
    }

    HRESULT stop() {
      {
        std::lock_guard lock {mutex_};
        if (shutdown_) {
          return MF_E_SHUTDOWN;
        }
        state_ = MF_STREAM_STATE_STOPPED;
        requests_.clear();
      }
      return queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
    }

    void shutdown() {
      {
        std::lock_guard lock {mutex_};
        shutdown_ = true;
        requests_.clear();
      }
      wake_.notify_all();
      if (worker_.joinable()) {
        worker_.join();
      }
      queue_->Shutdown();
      source_ = nullptr;
    }

    IMFStreamDescriptor *descriptor() const {
      return descriptor_.Get();
    }

    IMFAttributes *attributes() const {
      return attributes_.Get();
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback *callback, IUnknown *state) override {
      return queue_->BeginGetEvent(callback, state);
    }

    IFACEMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event) override {
      return queue_->EndGetEvent(result, event);
    }

    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **event) override {
      return queue_->GetEvent(flags, event);
    }

    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extended, HRESULT status, const PROPVARIANT *value) override {
      return queue_->QueueEventParamVar(type, extended, status, value);
    }

    // IMFMediaStream
    IFACEMETHODIMP GetMediaSource(IMFMediaSource **source) override {
      std::lock_guard lock {mutex_};
      if (shutdown_ || !source_) {
        return MF_E_SHUTDOWN;
      }
      *source = source_;
      (*source)->AddRef();
      return S_OK;
    }

    IFACEMETHODIMP GetStreamDescriptor(IMFStreamDescriptor **descriptor) override {
      return descriptor_.CopyTo(descriptor);
    }

    IFACEMETHODIMP RequestSample(IUnknown *token) override {
      {
        std::lock_guard lock {mutex_};
        if (shutdown_) {
          return MF_E_SHUTDOWN;
        }
        if (state_ != MF_STREAM_STATE_RUNNING) {
          return MF_E_INVALIDREQUEST;
        }
        requests_.emplace_back(token);
      }
      wake_.notify_all();
      return S_OK;
    }

    // IMFMediaStream2
    IFACEMETHODIMP SetStreamState(MF_STREAM_STATE state) override {
      std::lock_guard lock {mutex_};
      if (shutdown_) {
        return MF_E_SHUTDOWN;
      }
      state_ = state;
      return S_OK;
    }

    IFACEMETHODIMP GetStreamState(MF_STREAM_STATE *state) override {
      std::lock_guard lock {mutex_};
      *state = state_;
      return shutdown_ ? MF_E_SHUTDOWN : S_OK;
    }

    // IKsControl
    IFACEMETHODIMP KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    IFACEMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    IFACEMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

  private:
    static void set_attributes(IMFAttributes *attributes) {
      attributes->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
      attributes->SetUINT32(MF_DEVICESTREAM_STREAM_ID, 0);
      attributes->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
      attributes->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
    }

    void run() {
      while (true) {
        ComPtr<IUnknown> token;
        {
          std::unique_lock lock {mutex_};
          wake_.wait(lock, [this] {
            return shutdown_ || !requests_.empty();
          });
          // Pace the stream; applications request samples as fast as they can.
          while (!shutdown_ && MFGetSystemTime() < next_frame_) {
            const auto left = next_frame_ - MFGetSystemTime();
            wake_.wait_for(lock, std::chrono::microseconds(left / 10 + 1), [this] {
              return shutdown_;
            });
          }
          if (shutdown_) {
            return;
          }
          if (requests_.empty()) {
            continue;
          }
          token = requests_.front();
          requests_.pop_front();
          const auto now = MFGetSystemTime();
          next_frame_ = next_frame_ + FRAME_DURATION < now ? now + FRAME_DURATION : next_frame_ + FRAME_DURATION;
        }
        reader_.report_use();
        const auto status = deliver(token.Get());
        if (FAILED(status)) {
          queue_->QueueEventParamVar(MEError, GUID_NULL, status, nullptr);
        }
      }
    }

    HRESULT deliver(IUnknown *token) {
      ComPtr<IMFMediaBuffer> buffer;
      RETURN_IF_FAILED(MFCreateMemoryBuffer(camera::FRAME_SIZE, &buffer));
      BYTE *data = nullptr;
      RETURN_IF_FAILED(buffer->Lock(&data, nullptr, nullptr));
      reader_.read(data);
      buffer->Unlock();
      RETURN_IF_FAILED(buffer->SetCurrentLength(camera::FRAME_SIZE));

      ComPtr<IMFSample> sample;
      RETURN_IF_FAILED(MFCreateSample(&sample));
      RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));
      RETURN_IF_FAILED(sample->SetSampleTime(MFGetSystemTime()));
      RETURN_IF_FAILED(sample->SetSampleDuration(FRAME_DURATION));
      if (token) {
        RETURN_IF_FAILED(sample->SetUnknown(MFSampleExtension_Token, token));
      }
      return queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<ComPtr<IUnknown>> requests_;
    std::thread worker_;
    frame_reader_t reader_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFStreamDescriptor> descriptor_;
    ComPtr<IMFAttributes> attributes_;
    IMFMediaSource *source_ {nullptr};  // Owns this stream; cleared by shutdown().
    MF_STREAM_STATE state_ {MF_STREAM_STATE_STOPPED};
    LONGLONG next_frame_ {0};
    bool shutdown_ {false};
  };

  class source_t: public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFMediaSourceEx, IMFMediaSource, IMFMediaEventGenerator>, IMFGetService, IKsControl> {
  public:
    HRESULT RuntimeClassInitialize(IMFAttributes *activation, std::uint32_t index) {
      RETURN_IF_FAILED(MFCreateEventQueue(&queue_));
      RETURN_IF_FAILED(MFCreateAttributes(&attributes_, 4));
      if (activation) {
        // Keeps the symbolic link and category set by the Frame Server.
        RETURN_IF_FAILED(activation->CopyAllItems(attributes_.Get()));
      }
      RETURN_IF_FAILED(MakeAndInitialize<stream_t>(&stream_, this, index));
      IMFStreamDescriptor *descriptors[] {stream_->descriptor()};
      RETURN_IF_FAILED(MFCreatePresentationDescriptor(ARRAYSIZE(descriptors), descriptors, &presentation_));
      return presentation_->SelectStream(0);
    }

    ~source_t() override {
      Shutdown();
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback *callback, IUnknown *state) override {
      return queue_->BeginGetEvent(callback, state);
    }

    IFACEMETHODIMP EndGetEvent(IMFAsyncResult *result, IMFMediaEvent **event) override {
      return queue_->EndGetEvent(result, event);
    }

    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent **event) override {
      return queue_->GetEvent(flags, event);
    }

    IFACEMETHODIMP QueueEvent(MediaEventType type, REFGUID extended, HRESULT status, const PROPVARIANT *value) override {
      return queue_->QueueEventParamVar(type, extended, status, value);
    }

    // IMFMediaSource
    IFACEMETHODIMP GetCharacteristics(DWORD *characteristics) override {
      *characteristics = MFMEDIASOURCE_IS_LIVE;
      return shutdown_ ? MF_E_SHUTDOWN : S_OK;
    }

    IFACEMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor **descriptor) override {
      return shutdown_ ? MF_E_SHUTDOWN : presentation_->Clone(descriptor);
    }

    IFACEMETHODIMP Start(IMFPresentationDescriptor *descriptor, const GUID *format, const PROPVARIANT *position) override {
      if (!descriptor || !position) {
        return E_INVALIDARG;
      }
      if (format && *format != GUID_NULL) {
        return MF_E_UNSUPPORTED_TIME_FORMAT;
      }
      std::lock_guard lock {mutex_};
      if (shutdown_) {
        return MF_E_SHUTDOWN;
      }
      ComPtr<IUnknown> stream;
      RETURN_IF_FAILED(stream_.As(&stream));
      RETURN_IF_FAILED(queue_->QueueEventParamUnk(announced_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, stream.Get()));
      announced_ = true;
      PROPVARIANT time;
      PropVariantInit(&time);
      time.vt = VT_I8;
      time.hVal.QuadPart = MFGetSystemTime();
      RETURN_IF_FAILED(queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &time));
      return stream_->start();
    }

    IFACEMETHODIMP Stop() override {
      std::lock_guard lock {mutex_};
      if (shutdown_) {
        return MF_E_SHUTDOWN;
      }
      RETURN_IF_FAILED(stream_->stop());
      return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    }

    IFACEMETHODIMP Pause() override {
      return MF_E_INVALID_STATE_TRANSITION;
    }

    IFACEMETHODIMP Shutdown() override {
      std::lock_guard lock {mutex_};
      if (shutdown_) {
        return MF_E_SHUTDOWN;
      }
      shutdown_ = true;
      if (stream_) {
        stream_->shutdown();
      }
      return queue_ ? queue_->Shutdown() : S_OK;
    }

    // IMFMediaSourceEx
    IFACEMETHODIMP GetSourceAttributes(IMFAttributes **attributes) override {
      return shutdown_ ? MF_E_SHUTDOWN : attributes_.CopyTo(attributes);
    }

    IFACEMETHODIMP GetStreamAttributes(DWORD stream, IMFAttributes **attributes) override {
      if (shutdown_) {
        return MF_E_SHUTDOWN;
      }
      if (stream != 0) {
        return MF_E_INVALIDSTREAMNUMBER;
      }
      *attributes = stream_->attributes();
      (*attributes)->AddRef();
      return S_OK;
    }

    IFACEMETHODIMP SetD3DManager(IUnknown *) override {
      return S_OK;  // Frames stay in system memory.
    }

    // IMFGetService
    IFACEMETHODIMP GetService(REFGUID, REFIID, LPVOID *object) override {
      *object = nullptr;
      return MF_E_UNSUPPORTED_SERVICE;
    }

    // IKsControl
    IFACEMETHODIMP KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    IFACEMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

    IFACEMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG *) override {
      return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND);
    }

  private:
    std::mutex mutex_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFAttributes> attributes_;
    ComPtr<IMFPresentationDescriptor> presentation_;
    ComPtr<stream_t> stream_;
    bool announced_ {false};
    volatile bool shutdown_ {false};
  };

  // Windows creates this object, then asks it for the source.
  class activate_t: public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFActivate, IMFAttributes>> {
  public:
    HRESULT RuntimeClassInitialize(std::uint32_t index) {
      index_ = index;
      return MFCreateAttributes(&attributes_, 4);
    }

    IFACEMETHODIMP ActivateObject(REFIID iid, void **object) override {
      if (!source_) {
        RETURN_IF_FAILED(MakeAndInitialize<source_t>(&source_, attributes_.Get(), index_));
      }
      return source_.CopyTo(iid, object);
    }

    IFACEMETHODIMP ShutdownObject() override {
      if (source_) {
        source_->Shutdown();
        source_.Reset();
      }
      return S_OK;
    }

    IFACEMETHODIMP DetachObject() override {
      source_.Reset();
      return S_OK;
    }

#define FORWARD(name, parameters, arguments) \
  IFACEMETHODIMP name parameters override { \
    return attributes_->name arguments; \
  }
    FORWARD(GetItem, (REFGUID k, PROPVARIANT *v), (k, v))
    FORWARD(GetItemType, (REFGUID k, MF_ATTRIBUTE_TYPE *t), (k, t))
    FORWARD(CompareItem, (REFGUID k, REFPROPVARIANT v, BOOL *r), (k, v, r))
    FORWARD(Compare, (IMFAttributes * a, MF_ATTRIBUTES_MATCH_TYPE t, BOOL *r), (a, t, r))
    FORWARD(GetUINT32, (REFGUID k, UINT32 *v), (k, v))
    FORWARD(GetUINT64, (REFGUID k, UINT64 *v), (k, v))
    FORWARD(GetDouble, (REFGUID k, double *v), (k, v))
    FORWARD(GetGUID, (REFGUID k, GUID *v), (k, v))
    FORWARD(GetStringLength, (REFGUID k, UINT32 *l), (k, l))
    FORWARD(GetString, (REFGUID k, LPWSTR v, UINT32 s, UINT32 *l), (k, v, s, l))
    FORWARD(GetAllocatedString, (REFGUID k, LPWSTR *v, UINT32 *l), (k, v, l))
    FORWARD(GetBlobSize, (REFGUID k, UINT32 *s), (k, s))
    FORWARD(GetBlob, (REFGUID k, UINT8 *b, UINT32 s, UINT32 *l), (k, b, s, l))
    FORWARD(GetAllocatedBlob, (REFGUID k, UINT8 **b, UINT32 *s), (k, b, s))
    FORWARD(GetUnknown, (REFGUID k, REFIID i, LPVOID *v), (k, i, v))
    FORWARD(SetItem, (REFGUID k, REFPROPVARIANT v), (k, v))
    FORWARD(DeleteItem, (REFGUID k), (k))
    FORWARD(DeleteAllItems, (), ())
    FORWARD(SetUINT32, (REFGUID k, UINT32 v), (k, v))
    FORWARD(SetUINT64, (REFGUID k, UINT64 v), (k, v))
    FORWARD(SetDouble, (REFGUID k, double v), (k, v))
    FORWARD(SetGUID, (REFGUID k, REFGUID v), (k, v))
    FORWARD(SetString, (REFGUID k, LPCWSTR v), (k, v))
    FORWARD(SetBlob, (REFGUID k, const UINT8 *b, UINT32 s), (k, b, s))
    FORWARD(SetUnknown, (REFGUID k, IUnknown *v), (k, v))
    FORWARD(LockStore, (), ())
    FORWARD(UnlockStore, (), ())
    FORWARD(GetCount, (UINT32 * c), (c))
    FORWARD(GetItemByIndex, (UINT32 i, GUID *k, PROPVARIANT *v), (i, k, v))
    FORWARD(CopyAllItems, (IMFAttributes * a), (a))
#undef FORWARD

  private:
    ComPtr<IMFAttributes> attributes_;
    ComPtr<source_t> source_;
    std::uint32_t index_ {0};
  };

  class factory_t: public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
  public:
    explicit factory_t(std::uint32_t index):
        index_ {index} {
    }

    IFACEMETHODIMP CreateInstance(IUnknown *outer, REFIID iid, void **object) override {
      *object = nullptr;
      if (outer) {
        return CLASS_E_NOAGGREGATION;
      }
      ComPtr<activate_t> activate;
      RETURN_IF_FAILED(MakeAndInitialize<activate_t>(&activate, index_));
      return activate.CopyTo(iid, object);
    }

    IFACEMETHODIMP LockServer(BOOL lock) override {
      if (lock) {
        Module<InProc>::GetModule().IncrementObjectCount();
      } else {
        Module<InProc>::GetModule().DecrementObjectCount();
      }
      return S_OK;
    }

  private:
    std::uint32_t index_;
  };
}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    module_handle = module;
    DisableThreadLibraryCalls(module);
  }
  return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **object) {
  *object = nullptr;
  for (std::uint32_t index = 0; index < camera::COUNT; ++index) {
    if (clsid == camera::CAMERAS[index].clsid) {
      const auto factory = Make<factory_t>(index);
      return factory ? factory.CopyTo(iid, object) : E_OUTOFMEMORY;
    }
  }
  return CLASS_E_CLASSNOTAVAILABLE;
}

STDAPI DllCanUnloadNow() {
  return Module<InProc>::GetModule().Terminate() ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
  wchar_t path[MAX_PATH];
  const auto length = GetModuleFileNameW(module_handle, path, ARRAYSIZE(path));
  if (length == 0 || length >= ARRAYSIZE(path)) {
    return E_FAIL;
  }
  // The Frame Server runs as a service and only sees machine-wide classes.
  auto result = S_OK;
  for (const auto &identity : camera::CAMERAS) {
    const auto key = std::wstring {L"Software\\Classes\\CLSID\\"} + identity.clsid_text;
    const wchar_t name[] = L"Vibepollo client camera";
    auto status = RegSetKeyValueW(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, REG_SZ, name, sizeof(name));
    if (status == ERROR_SUCCESS) {
      status = RegSetKeyValueW(HKEY_LOCAL_MACHINE, (key + L"\\InprocServer32").c_str(), nullptr, REG_SZ, path, (length + 1) * sizeof(wchar_t));
    }
    if (status == ERROR_SUCCESS) {
      const wchar_t model[] = L"Both";
      status = RegSetKeyValueW(HKEY_LOCAL_MACHINE, (key + L"\\InprocServer32").c_str(), L"ThreadingModel", REG_SZ, model, sizeof(model));
    }
    if (status != ERROR_SUCCESS) {
      result = HRESULT_FROM_WIN32(status);
    }
  }
  return result;
}

STDAPI DllUnregisterServer() {
  auto result = S_OK;
  for (const auto &identity : camera::CAMERAS) {
    const auto status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, (std::wstring {L"Software\\Classes\\CLSID\\"} + identity.clsid_text).c_str());
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
      result = HRESULT_FROM_WIN32(status);
    }
  }
  return result;
}
