// Host side: decodes the client's camera and publishes it to the camera source.
#include "camera_api.h"
#include "camera_shared.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mfvirtualcamera.h>
#include <sddl.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

using Microsoft::WRL::ComPtr;

#define RETURN_IF_FAILED(expression) \
  do { \
    const HRESULT hr_ = (expression); \
    if (FAILED(hr_)) { \
      return hr_; \
    } \
  } while (0)

STDAPI DllRegisterServer();
STDAPI DllUnregisterServer();

namespace {
  std::atomic<int> registered {0};
}

struct client_camera_t {
  ~client_camera_t() {
    if (camera_) {
      camera_->Remove();
      camera_->Shutdown();
      camera_.Reset();
      // Leaves nothing behind if the host gets uninstalled. Opening registers again.
      if (--registered == 0) {
        DllUnregisterServer();
      }
    }
    decoder_.Reset();
    if (shared_) {
      UnmapViewOfFile(shared_);
    }
    if (mapping_) {
      CloseHandle(mapping_);
    }
    if (usage_) {
      UnmapViewOfFile(usage_);
    }
    if (usage_mapping_) {
      CloseHandle(usage_mapping_);
    }
    if (started_) {
      MFShutdown();
    }
  }

  HRESULT open(std::uint32_t flags, std::uint32_t index, const wchar_t *name) {
    RETURN_IF_FAILED(MFStartup(MF_VERSION));
    started_ = true;
    const bool is_private = flags & CLIENT_CAMERA_PRIVATE;
    const auto &identity = camera::CAMERAS[index];
    // System and administrators write. The Frame Server (Local Service) only reads.
    RETURN_IF_FAILED(create_mapping(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;LS)(A;;GRGW;;;OW)", is_private ? identity.local_frames_name : identity.frames_name, shared_, mapping_));
    shared_->frame_size = camera::FRAME_SIZE;
    MemoryBarrier();
    shared_->magic = camera::MAGIC;
    // The Frame Server reports here that an application is watching.
    RETURN_IF_FAILED(create_mapping(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)(A;;GRGW;;;OW)", is_private ? identity.local_usage_name : identity.usage_name, usage_, usage_mapping_));
    if (is_private) {
      return S_OK;
    }

    // Also repairs the registration after the host has moved.
    RETURN_IF_FAILED(DllRegisterServer());
    // The host runs as SYSTEM, so a camera for the "current user" would be invisible to the person using the PC.
    auto status = create_camera(MFVirtualCameraAccess_AllUsers, identity, name);
    if (FAILED(status)) {
      status = create_camera(MFVirtualCameraAccess_CurrentUser, identity, name);
    }
    return status;
  }

  bool in_use() const {
    const auto used_at = static_cast<ULONGLONG>(usage_->used_at_ms);
    return used_at != 0 && GetTickCount64() - used_at < camera::USAGE_TIMEOUT_MS;
  }

  HRESULT submit(const std::uint8_t *data, std::uint32_t size, std::uint32_t rotation) {
    rotation_ = rotation & 3;
    if (!decoder_) {
      RETURN_IF_FAILED(create_decoder());
    }

    ComPtr<IMFMediaBuffer> buffer;
    RETURN_IF_FAILED(MFCreateMemoryBuffer(size, &buffer));
    BYTE *target = nullptr;
    RETURN_IF_FAILED(buffer->Lock(&target, nullptr, nullptr));
    std::memcpy(target, data, size);
    buffer->Unlock();
    RETURN_IF_FAILED(buffer->SetCurrentLength(size));
    ComPtr<IMFSample> sample;
    RETURN_IF_FAILED(MFCreateSample(&sample));
    RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));
    RETURN_IF_FAILED(sample->SetSampleTime(time_));
    RETURN_IF_FAILED(sample->SetSampleDuration(10'000'000 / camera::FPS));
    time_ += 10'000'000 / camera::FPS;

    auto status = decoder_->ProcessInput(0, sample.Get(), 0);
    if (status == MF_E_NOTACCEPTING) {
      RETURN_IF_FAILED(drain());
      status = decoder_->ProcessInput(0, sample.Get(), 0);
    }
    if (FAILED(status)) {
      // Start over with the next key frame rather than staying broken.
      decoder_.Reset();
      return status;
    }
    return drain();
  }

private:
  template<class T>
  static HRESULT create_mapping(const wchar_t *access, const wchar_t *name, T *&view, HANDLE &mapping) {
    SECURITY_ATTRIBUTES security {sizeof(security), nullptr, FALSE};
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(access, SDDL_REVISION_1, &security.lpSecurityDescriptor, nullptr)) {
      return HRESULT_FROM_WIN32(GetLastError());
    }
    DWORD error = ERROR_SUCCESS;
    // A camera source left by a previous host opens these mappings for brief moments.
    for (int attempt = 0; attempt < 20; ++attempt) {
      mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE, 0, sizeof(T), name);
      error = GetLastError();
      if (!mapping || error != ERROR_ALREADY_EXISTS) {
        break;
      }
      // Never publish into memory that another program may have prepared.
      CloseHandle(mapping);
      mapping = nullptr;
      Sleep(25);
    }
    LocalFree(security.lpSecurityDescriptor);
    if (!mapping) {
      return HRESULT_FROM_WIN32(error);
    }
    view = static_cast<T *>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(T)));
    return view ? S_OK : HRESULT_FROM_WIN32(GetLastError());
  }

  HRESULT create_camera(MFVirtualCameraAccess access, const camera::identity_t &identity, const wchar_t *name) {
    // Resolved at run time: the function doesn't exist before Windows 11.
    const auto library = LoadLibraryExW(L"mfsensorgroup.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) {
      return HRESULT_FROM_WIN32(GetLastError());
    }
    const auto create = reinterpret_cast<decltype(&MFCreateVirtualCamera)>(GetProcAddress(library, "MFCreateVirtualCamera"));
    if (!create) {
      return E_NOTIMPL;
    }
    ComPtr<IMFVirtualCamera> camera;
    RETURN_IF_FAILED(create(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session, access, name, identity.clsid_text, nullptr, 0, &camera));
    const auto status = camera->Start(nullptr);
    if (FAILED(status)) {
      camera->Remove();
      camera->Shutdown();
      return status;
    }
    camera_ = camera;
    ++registered;
    return S_OK;
  }

  HRESULT create_decoder() {
    ComPtr<IMFTransform> decoder;
    RETURN_IF_FAILED(CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder)));
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(decoder->GetAttributes(&attributes))) {
      // Without this, the decoder holds frames back in case they need reordering.
      attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
    }
    ComPtr<IMFMediaType> input;
    RETURN_IF_FAILED(MFCreateMediaType(&input));
    RETURN_IF_FAILED(input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    RETURN_IF_FAILED(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264));
    RETURN_IF_FAILED(input->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive));
    RETURN_IF_FAILED(MFSetAttributeSize(input.Get(), MF_MT_FRAME_SIZE, camera::WIDTH, camera::HEIGHT));
    RETURN_IF_FAILED(decoder->SetInputType(0, input.Get(), 0));
    RETURN_IF_FAILED(select_output(decoder.Get()));
    RETURN_IF_FAILED(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    RETURN_IF_FAILED(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    decoder_ = decoder;
    return S_OK;
  }

  HRESULT select_output(IMFTransform *decoder) {
    for (DWORD index = 0;; ++index) {
      ComPtr<IMFMediaType> type;
      RETURN_IF_FAILED(decoder->GetOutputAvailableType(0, index, &type));
      GUID subtype {};
      type->GetGUID(MF_MT_SUBTYPE, &subtype);
      if (subtype != MFVideoFormat_NV12) {
        continue;
      }
      RETURN_IF_FAILED(decoder->SetOutputType(0, type.Get(), 0));
      UINT32 width = 0;
      UINT32 height = 0;
      RETURN_IF_FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height));
      coded_width_ = width;
      coded_height_ = height;
      stride_ = static_cast<UINT32>(MFGetAttributeUINT32(type.Get(), MF_MT_DEFAULT_STRIDE, width));
      width_ = width;
      height_ = height;
      MFVideoArea area {};
      if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8 *>(&area), sizeof(area), nullptr)) && area.Area.cx > 0 && area.Area.cy > 0) {
        // Drops the padding that encoders add to reach multiples of 16.
        width_ = std::min<UINT32>(width, area.Area.cx) & ~1U;
        height_ = std::min<UINT32>(height, area.Area.cy) & ~1U;
      }
      return S_OK;
    }
  }

  HRESULT drain() {
    while (true) {
      MFT_OUTPUT_STREAM_INFO info {};
      RETURN_IF_FAILED(decoder_->GetOutputStreamInfo(0, &info));
      ComPtr<IMFMediaBuffer> buffer;
      RETURN_IF_FAILED(MFCreateMemoryBuffer(info.cbSize, &buffer));
      ComPtr<IMFSample> sample;
      RETURN_IF_FAILED(MFCreateSample(&sample));
      RETURN_IF_FAILED(sample->AddBuffer(buffer.Get()));
      MFT_OUTPUT_DATA_BUFFER output {0, sample.Get(), 0, nullptr};
      DWORD flags = 0;
      const auto status = decoder_->ProcessOutput(0, 1, &output, &flags);
      if (output.pEvents) {
        output.pEvents->Release();
      }
      if (status == MF_E_TRANSFORM_NEED_MORE_INPUT) {
        return S_OK;
      }
      if (status == MF_E_TRANSFORM_STREAM_CHANGE) {
        RETURN_IF_FAILED(select_output(decoder_.Get()));
        continue;
      }
      RETURN_IF_FAILED(status);
      BYTE *data = nullptr;
      DWORD length = 0;
      RETURN_IF_FAILED(buffer->Lock(&data, nullptr, &length));
      if (length >= stride_ * coded_height_ * 3 / 2) {
        publish(data);
      }
      buffer->Unlock();
    }
  }

  // Rotates the picture upright, then fits it into the fixed camera format with black borders.
  void publish(const BYTE *picture) {
    const auto frame = shared_->published + 1;
    auto *luma = shared_->frames[(frame - 1) % camera::SLOTS];
    auto *chroma = luma + camera::WIDTH * camera::HEIGHT;
    const auto *source_chroma = picture + stride_ * coded_height_;

    if (rotation_ == 0 && width_ == camera::WIDTH && height_ == camera::HEIGHT) {
      for (UINT32 y = 0; y < camera::HEIGHT; ++y) {
        std::memcpy(luma + y * camera::WIDTH, picture + y * stride_, camera::WIDTH);
      }
      for (UINT32 y = 0; y < camera::HEIGHT / 2; ++y) {
        std::memcpy(chroma + y * camera::WIDTH, source_chroma + y * stride_, camera::WIDTH);
      }
    } else {
      std::memset(luma, 16, camera::WIDTH * camera::HEIGHT);
      std::memset(chroma, 128, camera::WIDTH * camera::HEIGHT / 2);
      const bool turned = rotation_ & 1;
      const auto upright_width = turned ? height_ : width_;
      const auto upright_height = turned ? width_ : height_;
      auto fit_width = camera::WIDTH;
      auto fit_height = static_cast<UINT32>(static_cast<std::uint64_t>(camera::WIDTH) * upright_height / upright_width);
      if (fit_height > camera::HEIGHT) {
        fit_height = camera::HEIGHT;
        fit_width = static_cast<UINT32>(static_cast<std::uint64_t>(camera::HEIGHT) * upright_width / upright_height);
      }
      fit_width = std::max(fit_width & ~1U, 2U);
      fit_height = std::max(fit_height & ~1U, 2U);
      const auto left = ((camera::WIDTH - fit_width) / 2) & ~1U;
      const auto top = ((camera::HEIGHT - fit_height) / 2) & ~1U;
      scale<1>(picture, width_, height_, luma + top * camera::WIDTH + left, fit_width, fit_height);
      scale<2>(source_chroma, width_ / 2, height_ / 2, chroma + top / 2 * camera::WIDTH + left, fit_width / 2, fit_height / 2);
    }

    MemoryBarrier();
    shared_->published_at_ms = static_cast<LONG64>(GetTickCount64());
    InterlockedExchange64(&shared_->published, frame);
  }

  // Nearest neighbour over pixels of `channels` bytes. Sizes are in pixels of that plane.
  template<UINT32 channels>
  void scale(const BYTE *source, UINT32 width, UINT32 height, BYTE *target, UINT32 target_width, UINT32 target_height) const {
    const bool turned = rotation_ & 1;
    const auto upright_width = turned ? height : width;
    const auto upright_height = turned ? width : height;
    for (UINT32 y = 0; y < target_height; ++y) {
      const auto v = y * upright_height / target_height;
      auto *row = target + y * camera::WIDTH;
      for (UINT32 x = 0; x < target_width; ++x) {
        const auto u = x * upright_width / target_width;
        UINT32 sx = u;
        UINT32 sy = v;
        switch (rotation_) {
          case 1:
            sx = v;
            sy = height - 1 - u;
            break;
          case 2:
            sx = width - 1 - u;
            sy = height - 1 - v;
            break;
          case 3:
            sx = width - 1 - v;
            sy = u;
            break;
          default:
            break;
        }
        std::memcpy(row + x * channels, source + sy * stride_ + sx * channels, channels);
      }
    }
  }

  bool started_ {false};
  HANDLE mapping_ {nullptr};
  camera::shared_t *shared_ {nullptr};
  HANDLE usage_mapping_ {nullptr};
  camera::usage_t *usage_ {nullptr};
  ComPtr<IMFVirtualCamera> camera_;
  ComPtr<IMFTransform> decoder_;
  UINT32 coded_width_ {0};
  UINT32 coded_height_ {0};
  UINT32 stride_ {0};
  UINT32 width_ {0};
  UINT32 height_ {0};
  UINT32 rotation_ {0};
  LONGLONG time_ {0};
};

extern "C" HRESULT __stdcall client_camera_open(std::uint32_t flags, std::uint32_t index, const wchar_t *name, client_camera_t **camera) {
  if (index >= camera::COUNT || !name) {
    return E_INVALIDARG;
  }
  auto created = std::make_unique<client_camera_t>();
  const auto status = created->open(flags, index, name);
  if (SUCCEEDED(status)) {
    *camera = created.release();
  }
  return status;
}

extern "C" HRESULT __stdcall client_camera_submit(client_camera_t *camera, const std::uint8_t *data, std::uint32_t size, std::uint32_t rotation) {
  return camera->submit(data, size, rotation);
}

extern "C" BOOL __stdcall client_camera_in_use(client_camera_t *camera) {
  return camera->in_use();
}

extern "C" void __stdcall client_camera_close(client_camera_t *camera) {
  delete camera;
}
