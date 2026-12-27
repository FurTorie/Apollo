// C interface between the host (built with MinGW) and this library (built with MSVC,
// because MinGW lacks the Windows 11 virtual camera headers).
#pragma once
#include <windows.h>
#include <cstdint>

extern "C" {
  struct client_camera_t;

  // Tests only: frames stay in this process tree and no camera is registered.
  constexpr std::uint32_t CLIENT_CAMERA_PRIVATE = 1;

  constexpr std::uint32_t CLIENT_CAMERA_COUNT = 2;

  // Creates camera number `index`. It stays visible, black, until client_camera_close().
  // The caller must have initialized COM for multithreading. Calls for one camera must not overlap.
  using client_camera_open_fn = HRESULT(__stdcall *)(std::uint32_t flags, std::uint32_t index, const wchar_t *name, client_camera_t **camera);

  // Whether an application is currently watching the camera.
  using client_camera_in_use_fn = BOOL(__stdcall *)(client_camera_t *camera);

  // Decodes one H.264 access unit (Annex B) and shows it.
  // rotation: clockwise quarter turns that make the picture upright.
  using client_camera_submit_fn = HRESULT(__stdcall *)(client_camera_t *camera, const std::uint8_t *data, std::uint32_t size, std::uint32_t rotation);

  using client_camera_close_fn = void(__stdcall *)(client_camera_t *camera);
}
