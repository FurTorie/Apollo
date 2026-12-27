// Encodes a known picture, sends it through the library and reads it back from the camera source.
#include "camera_api.h"
#include "camera_shared.h"
#include <codecapi.h>
#include <strmif.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>
using Microsoft::WRL::ComPtr;
#define CHECK(x) do { const HRESULT h_ = (x); if (FAILED(h_)) { printf("FAILED 0x%08lX: %s\n", h_, #x); return 1; } } while (0)

// Bright top-left quarter on a dark picture, so that each rotation has its own signature.
static std::vector<BYTE> picture() {
  std::vector<BYTE> p(1280 * 720 * 3 / 2, 128); memset(p.data(), 40, 1280 * 720);
  for (int y = 0; y < 360; ++y) memset(p.data() + y * 1280, 210, 640); return p;
}

static int encode(std::vector<std::vector<BYTE>> &units) {
  ComPtr<IMFTransform> encoder; CHECK(CoCreateInstance(CLSID_CMSH264EncoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&encoder)));
  auto type = [](REFGUID subtype) { ComPtr<IMFMediaType> t; MFCreateMediaType(&t); t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); t->SetGUID(MF_MT_SUBTYPE, subtype); t->SetUINT32(MF_MT_AVG_BITRATE, 4000000); t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive); MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, 1280, 720); MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, 30, 1); return t; };
  ComPtr<ICodecAPI> api; if (SUCCEEDED(encoder.As(&api))) { VARIANT v; VariantInit(&v); v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE; api->SetValue(&CODECAPI_AVLowLatencyMode, &v); }
  CHECK(encoder->SetOutputType(0, type(MFVideoFormat_H264).Get(), 0)); CHECK(encoder->SetInputType(0, type(MFVideoFormat_NV12).Get(), 0)); CHECK(encoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
  const auto p = picture();
  for (int n = 0; n < 40; ++n) {
    ComPtr<IMFMediaBuffer> b; CHECK(MFCreateMemoryBuffer((DWORD) p.size(), &b)); BYTE *d; b->Lock(&d, nullptr, nullptr); memcpy(d, p.data(), p.size()); b->Unlock(); b->SetCurrentLength((DWORD) p.size());
    ComPtr<IMFSample> s; CHECK(MFCreateSample(&s)); s->AddBuffer(b.Get()); s->SetSampleTime(n * 333333LL); s->SetSampleDuration(333333); CHECK(encoder->ProcessInput(0, s.Get(), 0));
    while (true) { MFT_OUTPUT_STREAM_INFO i {}; encoder->GetOutputStreamInfo(0, &i); ComPtr<IMFMediaBuffer> o; MFCreateMemoryBuffer(i.cbSize ? i.cbSize : 2000000, &o); ComPtr<IMFSample> os; MFCreateSample(&os); os->AddBuffer(o.Get()); MFT_OUTPUT_DATA_BUFFER ob {0, os.Get(), 0, nullptr}; DWORD st = 0; const auto h = encoder->ProcessOutput(0, 1, &ob, &st); if (h == MF_E_TRANSFORM_NEED_MORE_INPUT) break; CHECK(h); DWORD len; o->Lock(&d, nullptr, &len); units.emplace_back(d, d + len); o->Unlock(); }
  }
  printf("%zu access units, first %zu bytes\n", units.size(), units.empty() ? 0 : units[0].size()); return units.size() >= 30 ? 0 : 1;
}

int main() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED); MFStartup(MF_VERSION); std::vector<std::vector<BYTE>> units; if (encode(units)) return 1;
  const auto dll = LoadLibraryW(L"vibepollo_camera.dll"); if (!dll) { printf("FAILED to load the library\n"); return 1; }
  const auto open = (client_camera_open_fn) GetProcAddress(dll, "client_camera_open"); const auto submit = (client_camera_submit_fn) GetProcAddress(dll, "client_camera_submit"); const auto in_use = (client_camera_in_use_fn) GetProcAddress(dll, "client_camera_in_use"); const auto close = (client_camera_close_fn) GetProcAddress(dll, "client_camera_close");
  const auto get = (HRESULT(WINAPI *)(REFCLSID, REFIID, void **)) GetProcAddress(dll, "DllGetClassObject");
  int failures = 0;
  client_camera_t *cameras[camera::COUNT] {}; ComPtr<IMFActivate> activates[camera::COUNT]; ComPtr<IMFSourceReader> readers[camera::COUNT];
  for (UINT32 index = 0; index < camera::COUNT; ++index) {
    CHECK(open(CLIENT_CAMERA_PRIVATE, index, L"Test", &cameras[index]));
    ComPtr<IClassFactory> factory; CHECK(get(camera::CAMERAS[index].clsid, IID_PPV_ARGS(&factory))); CHECK(factory->CreateInstance(nullptr, IID_PPV_ARGS(&activates[index]))); ComPtr<IMFMediaSource> source; CHECK(activates[index]->ActivateObject(IID_PPV_ARGS(&source))); CHECK(MFCreateSourceReaderFromMediaSource(source.Get(), nullptr, &readers[index]));
  }
  client_camera_t *duplicate = nullptr; if (SUCCEEDED(open(CLIENT_CAMERA_PRIVATE, 0, L"Test", &duplicate)) || SUCCEEDED(open(CLIENT_CAMERA_PRIVATE, 2, L"Test", &duplicate))) { printf("WRONG: duplicate or unknown camera accepted\n"); ++failures; }
  std::vector<BYTE> frame;
  const auto read = [&](UINT32 index) { for (int n = 0; n < 4;) { DWORD i, f; LONGLONG t; ComPtr<IMFSample> s; CHECK(readers[index]->ReadSample(0, 0, &i, &f, &t, &s)); if (!s) continue; ++n; ComPtr<IMFMediaBuffer> b; CHECK(s->ConvertToContiguousBuffer(&b)); BYTE *d; DWORD len; b->Lock(&d, nullptr, &len); frame.assign(d, d + len); b->Unlock(); } return 0; };
  const auto expect_use = [&](bool front, bool back, const char *when) { const bool good = !!in_use(cameras[0]) == front && !!in_use(cameras[1]) == back; printf("use %s: %s\n", when, good ? "ok" : "WRONG"); failures += !good; };
  // Expected bright quarter of the upright picture, as (x, y) in halves.
  const int bright[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
  expect_use(false, false, "before watching");
  for (UINT32 index = 0; index < camera::COUNT; ++index) for (UINT32 rotation = 0; rotation < 4; ++rotation) {
    const auto begin = GetTickCount64(); for (const auto &unit : units) CHECK(submit(cameras[index], unit.data(), (UINT32) unit.size(), rotation)); const auto spent = GetTickCount64() - begin;
    if (read(index)) return 1;
    const int w = rotation & 1 ? 404 : 1280, left = (1280 - w) / 2; bool good = true;
    for (int qy = 0; qy < 2; ++qy) for (int qx = 0; qx < 2; ++qx) { const int v = frame[(180 + qy * 360) * 1280 + left + w / 4 + qx * w / 2]; const bool want = qx == bright[rotation][0] && qy == bright[rotation][1]; if (want ? v < 180 : v > 80) good = false; }
    if (rotation & 1 && (frame[360 * 1280 + 100] > 20 || frame[360 * 1280 + 1180] > 20)) good = false;
    printf("camera %u rotation %u: %s, %.1f ms per frame\n", index, rotation, good ? "ok" : "WRONG", spent / (double) units.size()); failures += !good;
    if (index == 0 && rotation == 0) expect_use(true, false, "watching the front");
  }
  Sleep(2300); expect_use(false, false, "after watching");
  if (read(0)) return 1; if (frame[180 * 1280 + 320] > 20) { printf("WRONG: an idle camera must be black\n"); ++failures; }
  expect_use(true, false, "watching the front again");
  // Garbage must be survivable.
  std::vector<BYTE> junk(5000, 0x5a); submit(cameras[0], junk.data(), (UINT32) junk.size(), 0); for (const auto &unit : units) submit(cameras[0], unit.data(), (UINT32) unit.size(), 0);
  for (UINT32 index = 0; index < camera::COUNT; ++index) { readers[index].Reset(); activates[index]->ShutdownObject(); close(cameras[index]); } printf(failures ? "FAILED\n" : "PASSED\n"); return failures;
}
