#include "capture.h"
#include <wil/com.h>
#include <wincodec.h>
#include <objidl.h>
#include <utility>

namespace Vista {

ScreenBitmap& ScreenBitmap::operator=(ScreenBitmap&& other) noexcept {
  if (this != &other) {
    if (bitmap) DeleteObject(bitmap);
    bitmap = std::exchange(other.bitmap, nullptr);
    bits = std::exchange(other.bits, nullptr);
    width = std::exchange(other.width, 0);
    height = std::exchange(other.height, 0);
  }
  return *this;
}

ScreenBitmap::~ScreenBitmap() {
  if (bitmap) DeleteObject(bitmap);
}

ScreenBitmap captureScreen(const RECT& r, int width, int height) {
  const int w = r.right - r.left, h = r.bottom - r.top;
  ScreenBitmap shot;
  if (w <= 0 || h <= 0 || width <= 0 || height <= 0) return shot;

  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = width;
  bi.bmiHeader.biHeight = -height;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  shot.bitmap = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &shot.bits, nullptr, 0);
  if (shot.bitmap) {
    shot.width = width;
    shot.height = height;
    HGDIOBJ old = SelectObject(mem, shot.bitmap);
    if (width == w && height == h) {
      BitBlt(mem, 0, 0, w, h, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    } else {
      SetStretchBltMode(mem, HALFTONE);
      SetBrushOrgEx(mem, 0, 0, nullptr);
      StretchBlt(mem, 0, 0, width, height, screen, r.left, r.top, w, h, SRCCOPY | CAPTUREBLT);
    }
    SelectObject(mem, old);
  }
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  return shot;
}

std::vector<BYTE> captureScreenPng(const RECT& r) {
  const auto shot = captureScreen(r, r.right - r.left, r.bottom - r.top);
  if (!shot) return {};
  const int w = shot.width, h = shot.height;
  std::vector<BYTE> png;
  wil::com_ptr<IWICImagingFactory> factory;
  wil::com_ptr<IWICBitmap> bitmap;
  wil::com_ptr<IStream> stream;
  wil::com_ptr<IWICBitmapEncoder> encoder;
  wil::com_ptr<IWICBitmapFrameEncode> frame;
  HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
  if (SUCCEEDED(hr)) {
    hr = factory->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGR, w * 4, w * h * 4, static_cast<BYTE*>(shot.bits),
                                         &bitmap);
  }
  if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
  if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
  if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
  if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
  if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
  // WriteSource converts to whatever format the encoder settles on
  if (SUCCEEDED(hr)) hr = frame->WriteSource(bitmap.get(), nullptr);
  if (SUCCEEDED(hr)) hr = frame->Commit();
  if (SUCCEEDED(hr)) hr = encoder->Commit();
  STATSTG stat{};
  if (SUCCEEDED(hr)) hr = stream->Stat(&stat, STATFLAG_NONAME);
  if (SUCCEEDED(hr)) {
    png.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    LARGE_INTEGER start{};
    ULONG read = 0;
    hr = stream->Seek(start, STREAM_SEEK_SET, nullptr);
    if (SUCCEEDED(hr)) hr = stream->Read(png.data(), static_cast<ULONG>(png.size()), &read);
    if (FAILED(hr) || read != png.size()) png.clear();
  }
  return png;
}

}  // namespace Vista
