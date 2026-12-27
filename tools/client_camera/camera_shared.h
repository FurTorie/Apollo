// Memory shared between the host, which writes camera frames, and the camera
// source, which Windows loads into its own Frame Server process.
#pragma once
#include <windows.h>
#include <cstdint>

namespace camera {
  // {7C2F6E0B-5B0E-4B7E-9C5D-2B7B6E1A9D41}
  inline constexpr CLSID SOURCE_CLSID {0x7c2f6e0b, 0x5b0e, 0x4b7e, {0x9c, 0x5d, 0x2b, 0x7b, 0x6e, 0x1a, 0x9d, 0x41}};
  inline constexpr wchar_t SOURCE_CLSID_TEXT[] = L"{7C2F6E0B-5B0E-4B7E-9C5D-2B7B6E1A9D41}";
  inline constexpr wchar_t MAPPING_NAME[] = L"Global\\VibepolloClientCamera";
  inline constexpr wchar_t LOCAL_MAPPING_NAME[] = L"Local\\VibepolloClientCamera";  // Tests only.

  inline constexpr std::uint32_t MAGIC = 0x4d414356;  // "VCAM"
  inline constexpr std::uint32_t WIDTH = 1280;
  inline constexpr std::uint32_t HEIGHT = 720;
  inline constexpr std::uint32_t FPS = 30;
  inline constexpr std::uint32_t FRAME_SIZE = WIDTH * HEIGHT * 3 / 2;  // NV12
  inline constexpr std::uint32_t SLOTS = 3;

  struct shared_t {
    std::uint32_t magic;
    std::uint32_t frame_size;
    // Number of published frames. Frame n lives in slot (n - 1) % SLOTS, so the
    // newest one stays untouched while the writer fills the next slots.
    volatile LONG64 published;
    volatile LONG64 published_at_ms;  // GetTickCount64()
    std::uint8_t frames[SLOTS][FRAME_SIZE];
  };
}  // namespace camera
