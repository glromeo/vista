#pragma once

#include <windows.h>
#include <vector>

namespace Vista {

// Pixels taken from the screen: a 32bpp top-down DIB section, `bits` its pixels (BGRX)
struct ScreenBitmap {
  HBITMAP bitmap = nullptr;
  void* bits = nullptr;
  int width = 0, height = 0;
  ScreenBitmap() = default;
  ScreenBitmap(const ScreenBitmap&) = delete;
  ScreenBitmap& operator=(const ScreenBitmap&) = delete;
  ScreenBitmap(ScreenBitmap&& other) noexcept { *this = std::move(other); }
  ScreenBitmap& operator=(ScreenBitmap&& other) noexcept;
  ~ScreenBitmap();
  explicit operator bool() const { return bitmap != nullptr; }
};

// What is on the screen in `r` (physical px, screen coordinates). Taken from the screen, so with
// everything drawn there: iframes, GPU content, a popup's own window. Empty if it fails.
ScreenBitmap captureScreen(const RECT& r);

// The same, as a PNG; empty if it fails. Needs COM on the calling thread.
std::vector<BYTE> captureScreenPng(const RECT& r);

}  // namespace Vista
