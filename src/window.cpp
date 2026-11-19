#include "webview.h"
#include "logger.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <mutex>
#include <vector>
#include <dwmapi.h>
#include <ole2.h>
#include <shlwapi.h>
#include <wrl.h>

using namespace Microsoft::WRL;

#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#define DWMWCP_ROUND 2

static constexpr LPCWSTR cnVistaWindow = L"VistaWindow";
static constexpr LPCWSTR cnDragImage = L"VistaDragImage";

static HINSTANCE gInstance = GetModuleHandle(nullptr);

int GetBorderSize(HWND hWnd) {
  const UINT dpi = GetDpiForWindow(hWnd);
  return GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
}

/*
 * NOTE: The current limitation of 1px wide resize area at the top is not an easy nut to crack
 * chromium compromises the drawing area of the toolbar allowing for it to be inset but since
 * we render using html it gets tricky because that top padding would have to be removed from
 * the html and painted natively with the webview leaving the top gap on resize.
 * I have to stop obsess over this, after all top resizing is still possible that the 1px available.
 */

HWND WebView::createWindow(int nWidth, int nHeight) {
  static std::once_flag isRegisterClassExW;
  std::call_once(isRegisterClassExW, []() {
    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.hInstance = gInstance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpfnWndProc = WebView::WndProc;
    wc.lpszClassName = cnVistaWindow;
    if (!RegisterClassExW(&wc)) {
      MessageBoxW(nullptr, L"VistaWindow class registration failed!", L"Error", MB_ICONERROR);
    }
  });

  HWND hWnd = CreateWindowExW(
    WS_EX_OVERLAPPEDWINDOW,
    cnVistaWindow,
    L"Vista Window",
    WS_OVERLAPPED | WS_MAXIMIZEBOX | WS_THICKFRAME & ~WS_CAPTION,
    opts.x, opts.y, nWidth, nHeight,
    nullptr,
    nullptr,
    gInstance,
    this
  );
  if (!hWnd) {
    MessageBoxW(nullptr, L"Vista Window creation failed!", L"Error", MB_ICONERROR);
    return nullptr;
  }
  // Extend into client area make sure margins is -1 so to get resize areas
  MARGINS margins = {-1};
  DwmExtendFrameIntoClientArea(hWnd, &margins);
  // Calculate initial border size
  borderSize = GetBorderSize(hWnd);
  // Force reposition of the window to trigger WM_NCCALCSIZE
  SetWindowPos(hWnd, nullptr, 0, 0, nWidth, nHeight, SWP_FRAMECHANGED | SWP_NOMOVE);
  return hWnd;
}

LRESULT CALLBACK WebView::WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  const auto self = reinterpret_cast<WebView*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE:
      // Associates the WebView* instance with the window via GWLP_USERDATA
      // Extracts 'this' pointer from CREATESTRUCT for later retrieval
      SetWindowLongPtrW(
        hWnd,
        GWLP_USERDATA,
        reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams)
      );
      return TRUE;
    case WM_NCCALCSIZE:
      // Adjusts client area to create resize borders in non-client area
      if (wParam == TRUE && lParam != NULL) {
        NCCALCSIZE_PARAMS* pParams = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
        auto borderSize = self->borderSize;
        pParams->rgrc[0].top += IsZoomed(hWnd) ? borderSize : 2;
        pParams->rgrc[0].right -= borderSize;
        pParams->rgrc[0].bottom -= borderSize;
        pParams->rgrc[0].left += borderSize;
        return FALSE;
      }
      break;
    case WM_READY:
      // Custom message: Posted when WebView2 controller is created
      // Triggers onReady() to configure settings and virtual host mapping
      self->onReady();
      return TRUE;
    case WM_TASK:
      // Custom message: Cross-thread task execution mechanism
      // Calls processTasks() to execute queued lambdas from task queue
      if (self->view) {
        self->processTasks();
      }
      return TRUE;
    case WM_DPICHANGED: {
      // Recalculate border size when DPI changes
      self->borderSize = GetBorderSize(hWnd);
      // Also resize WebView2
      if (self->ctrl) {
        self->onResize();
      }
      return TRUE;
    }
    case WM_SIZE:
      // Triggers onResize() to update WebView2 bounds
      // Ensures WebView2 fills the client area
      if (self->ctrl) {
        self->onResize();
        // maximizing and restoring end no size-move loop, so the page hears of them here
        if ((wParam == SIZE_MAXIMIZED || wParam == SIZE_RESTORED) && (wParam == SIZE_MAXIMIZED) != self->maximized) {
          self->postPlacement();
        }
      }
      return TRUE;
    case WM_MOVE:
      // WebView2 doesn't watch its parent window: told nothing, the page's screenX/screenY stay
      // where the window was created, and the page can't tell that it moved (wizkit's popup layer
      // closes an unbounded popup on it, as the surface doesn't follow the window)
      if (self->ctrl) {
        self->ctrl->NotifyParentWindowPositionChanged();
      }
      return 0;
    case WM_EXITSIZEMOVE:
      // A move or resize by the user ended: the page saves where the window is
      self->postPlacement();
      return 0;
    case WM_CLOSE:
      // A page that handles closing is asked first, and closes the window itself with
      // chrome.vista.close(); one that does not answer in time is closed anyway
      if (!self->forceClose && self->asksBeforeClose && self->view) {
        self->view->PostWebMessageAsJson(L"{\"type\":\"closing\"}");
        SetTimer(hWnd, CLOSE_TIMER, CLOSE_TIMEOUT_MS, nullptr);
        return 0;
      }
      break;
    case WM_TIMER:
      if (wParam == SHOW_TIMER) {
        logger.info("Page did not load in time, showing its window");
        self->show();
        return 0;
      }
      if (wParam == SNAP_TIMER) {
        self->checkSnap();
        return 0;
      }
      if (wParam == DRAG_IMAGE_TIMER) {
        self->checkDragImage();
        return 0;
      }
      if (wParam == CLOSE_TIMER) {
        logger.info("Page did not close its window in time, closing it");
        KillTimer(hWnd, CLOSE_TIMER);
        DestroyWindow(hWnd);
        return 0;
      }
      break;
    case WM_DESTROY:
      // Posts quit message to exit message loop
      // Calls onClose() to clean up WebView2 resources
      logger.debug("Window destroyed");
      self->closed = true;
      self->hideDragImage();
      if (self->dragImageWindow) {
        RevokeDragDrop(self->dragImageWindow);
        DestroyWindow(self->dragImageWindow);
        self->dragImageWindow = nullptr;
      }
      PostQuitMessage(0);
      self->onClose();
      return TRUE;
  }
  return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void pressKeys(std::initializer_list<WORD> keys) {
  std::vector<INPUT> inputs;
  for (WORD key : keys) inputs.push_back({.type = INPUT_KEYBOARD, .ki = {.wVk = key}});
  for (auto key = std::rbegin(keys); key != std::rend(keys); ++key) {
    inputs.push_back({.type = INPUT_KEYBOARD, .ki = {.wVk = *key, .dwFlags = KEYEVENTF_KEYUP}});
  }
  SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
}

// The Snap Layouts flyout, if it is the foreground window: explorer's XAML host, which Esc closes
static HWND snapFlyout() {
  HWND fg = GetForegroundWindow();
  wchar_t name[64]{};
  return fg && GetClassNameW(fg, name, 64) && wcscmp(name, L"XamlExplorerHostIslandWindow") == 0 ? fg : nullptr;
}

void WebView::snap() const {
  // pressed again while it is up, Win+Z would not leave it be
  if (snapFlyout()) return;
  pressKeys({VK_LWIN, 'Z'});
  snapAt = GetTickCount64();
  KillTimer(hWnd, SNAP_TIMER);
}

void WebView::unsnap(double x, double y, double width, double height) const {
  if (!snapAt) return;  // nothing opened, or already closed
  const double scale = GetDpiForWindow(hWnd) / 96.0 * [this] {
    double zoom = 1;
    return ctrl && SUCCEEDED(ctrl->get_ZoomFactor(&zoom)) ? zoom : 1;
  }();
  POINT origin{};  // the view fills the client area
  ClientToScreen(hWnd, &origin);
  snapButton = {
    origin.x + static_cast<LONG>(x * scale),
    origin.y + static_cast<LONG>(y * scale),
    origin.x + static_cast<LONG>((x + width) * scale),
    origin.y + static_cast<LONG>((y + height) * scale),
  };
  checkSnap();
  if (snapAt) SetTimer(hWnd, SNAP_TIMER, SNAP_POLL_MS, nullptr);
}

void WebView::checkSnap() const {
  const auto done = [this] {
    snapAt = 0;
    KillTimer(hWnd, SNAP_TIMER);
  };
  HWND flyout = snapFlyout();
  if (!flyout) {
    // gone - a layout picked, a click elsewhere - unless it is yet to show: Win+Z takes a moment
    if (GetTickCount64() - snapAt > 1000) done();
    return;
  }
  POINT cursor{};
  RECT rect{};
  GetCursorPos(&cursor);
  if (PtInRect(&snapButton, cursor) || (GetWindowRect(flyout, &rect) && PtInRect(&rect, cursor))) return;
  // Esc reaches the flyout, the foreground window
  pressKeys({VK_ESCAPE});
  done();
}

void WebView::dragStart(int startX, int startY) const {
  RECT windowRect;
  GetWindowRect(hWnd, &windowRect);
  dragInfo = std::make_unique<DragInfo>();
  dragInfo->startX = startX;
  dragInfo->startY = startY;
  dragInfo->startRect = windowRect;
}

void WebView::dragMove(int dragX, int dragY) const {
  float scale = GetDpiForWindow(hWnd) / 96.0f;
  int deltaX = static_cast<int>((dragX - dragInfo->startX) * scale);
  int deltaY = static_cast<int>((dragY - dragInfo->startY) * scale);
  SetWindowPos(
    hWnd,
    nullptr,
    dragInfo->startRect.left + deltaX,
    dragInfo->startRect.top + deltaY,
    0, 0,
    SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
  );
}

// What takes a dragged tab dropped on the drag image's window, over another application's window: a
// move, so the cursor says so and the page tears the tab off, as it would on a refused drop
class DragImageTarget : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDropTarget> {
  static DWORD effect(DWORD allowed) { return allowed & DROPEFFECT_MOVE ? DROPEFFECT_MOVE : DROPEFFECT_NONE; }

public:
  STDMETHODIMP DragEnter(IDataObject*, DWORD, POINTL, DWORD* allowed) override {
    *allowed = effect(*allowed);
    return S_OK;
  }
  STDMETHODIMP DragOver(DWORD, POINTL, DWORD* allowed) override {
    *allowed = effect(*allowed);
    return S_OK;
  }
  STDMETHODIMP DragLeave() override { return S_OK; }
  STDMETHODIMP Drop(IDataObject*, DWORD, POINTL, DWORD* allowed) override {
    *allowed = effect(*allowed);
    return S_OK;
  }
};

// The top-level window under the cursor other than `skip` - the drag image's, hit-tested while it is
// the drop target: WindowFromPoint, or the first window below it in z-order that has the point
static HWND rootUnder(POINT cursor, HWND skip) {
  if (HWND under = WindowFromPoint(cursor)) {
    if (HWND root = GetAncestor(under, GA_ROOT); root != skip) return root;
  }
  for (HWND w = GetWindow(skip, GW_HWNDNEXT); w; w = GetWindow(w, GW_HWNDNEXT)) {
    if (!IsWindowVisible(w)) continue;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) continue;
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (RECT r{}; !cloaked && GetWindowRect(w, &r) && PtInRect(&r, cursor)) return w;
  }
  return nullptr;
}

// The window showing a drag image whose hook is installed on this thread: a low-level mouse hook is
// called on the thread that installed it
static thread_local const WebView* dragImageOwner = nullptr;

LRESULT CALLBACK WebView::onDragImageMouse(int code, WPARAM wParam, LPARAM lParam) {
  if (const WebView* self = dragImageOwner; code == HC_ACTION && self && self->dragImageWindow) {
    const auto* mouse = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
    // at once, rather than at the timer's next tick
    if (wParam == WM_MOUSEMOVE) {
      self->followDragImage(mouse->pt);
    } else if (wParam == WM_LBUTTONUP) {
      // the drag is over: hidden now, the hook removed by the timer, outside it
      self->dragImageReleased = true;
      if (!self->dragImageTarget) ShowWindow(self->dragImageWindow, SW_HIDE);
    }
  }
  return CallNextHookEx(nullptr, code, wParam, lParam);
}

void WebView::followDragImage(POINT cursor) const {
  if (dragImageReleased) return;
  // over this window the page draws the tab itself. WindowFromPoint passes through the drag image's
  // own window while it is layered and transparent; the view's windows are this one's children
  HWND under = rootUnder(cursor, dragImageWindow);
  bool away = under != hWnd;
  // or where the window would cut what the page draws: the picture, the same size, takes over there
  if (RECT client{}; !away && dragImage && GetClientRect(hWnd, &client)) {
    MapWindowPoints(hWnd, nullptr, reinterpret_cast<POINT*>(&client), 2);
    const LONG left = cursor.x - dragImageAt.x, top = cursor.y - dragImageAt.y;
    const RECT picture{left, top, left + dragImage.width, top + dragImage.height};
    RECT within{};
    away = !IntersectRect(&within, &picture, &client) || !EqualRect(&within, &picture);
  }
  if (away != dragImageAway) {
    // the page hides its own, and takes the picture the first time
    dragImageAway = away;
    view->PostWebMessageAsJson(away ? L"{\"type\":\"dragImageAway\",\"payload\":{\"away\":true}}"
                                    : L"{\"type\":\"dragImageAway\",\"payload\":{\"away\":false}}");
  }
  if (!dragImageWindow) return;
  // over no window of this app - the desktop, another application - the drop is the picture's
  bool target = away && dragImage && under;
  if (target) {
    for (const WebView* window : windows()) {
      if (window->hWnd == under) {
        target = false;
        break;
      }
    }
  }
  if (target != dragImageTarget) {
    dragImageTarget = target;
    const LONG_PTR ex = GetWindowLongPtrW(dragImageWindow, GWL_EXSTYLE);
    SetWindowLongPtrW(dragImageWindow, GWL_EXSTYLE, target ? ex & ~WS_EX_TRANSPARENT : ex | WS_EX_TRANSPARENT);
  }
  const bool shown = away && dragImage;
  SetWindowPos(dragImageWindow, HWND_TOPMOST, cursor.x - dragImageAt.x, cursor.y - dragImageAt.y, 0, 0,
               SWP_NOSIZE | SWP_NOACTIVATE | (shown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

void WebView::checkDragImage() const {
  // GetAsyncKeyState's VK_LBUTTON is the physical left button, the primary one may be the right
  const int primary = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
  if (!(GetAsyncKeyState(primary) & 0x8000)) {
    hideDragImage();
  } else if (POINT cursor{}; dragImageWindow && GetCursorPos(&cursor)) {
    followDragImage(cursor);
  }
}

void WebView::takeDragImage(int x, int y, int width, int height, double scale, double atX, double atY,
                            const std::vector<DragShape>& shapes) const {
  dragImage = {};
  dragImageShape.clear();
  dragImageRadius.clear();
  HWND h = hWnd;
  if (!h || width <= 0 || height <= 0 || !(scale > 0 && scale <= 1)) return;
  const double k = GetDpiForWindow(h) / 96.0;
  RECT client{};
  GetClientRect(h, &client);
  RECT r{std::lround(x * k), std::lround(y * k), std::lround((x + width) * k), std::lround((y + height) * k)};
  if (!IntersectRect(&r, &r, &client)) return;
  // the pointer on the part of the rect within the window
  dragImageAt = {std::lround(((x + atX) * k - r.left) * scale), std::lround(((y + atY) * k - r.top) * scale)};
  // on the picture: from the clipped rect's corner
  const auto px = [&](double css, double from) { return std::lround(((css * k) - from) * scale); };
  for (const auto& shape : shapes) {
    if (shape.width <= 0 || shape.height <= 0) continue;
    dragImageShape.push_back({px(x + shape.x, r.left), px(y + shape.y, r.top), px(x + shape.x + shape.width, r.left),
                              px(y + shape.y + shape.height, r.top)});
    dragImageRadius.push_back(std::lround(shape.radius * k * scale));
  }
  MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&r), 2);
  dragImage = Vista::captureScreen(r, std::max(1L, std::lround((r.right - r.left) * scale)),
                                   std::max(1L, std::lround((r.bottom - r.top) * scale)));
  // taken during a drag: shown at once, if the cursor is away
  if (dragImageTracking) applyDragImage();
}

// The picture in the window, cut to what the page drew
void WebView::applyDragImage() const {
  if (!dragImageWindow || !dragImage) return;
  POINT cursor{};
  GetCursorPos(&cursor);
  POINT at{cursor.x - dragImageAt.x, cursor.y - dragImageAt.y}, origin{};
  SIZE size{dragImage.width, dragImage.height};
  HDC screen = GetDC(nullptr);
  HDC mem = CreateCompatibleDC(screen);
  HGDIOBJ old = SelectObject(mem, dragImage.bitmap);
  // the constant alpha alone, not the pixels': solid
  BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, 0};
  UpdateLayeredWindow(dragImageWindow, screen, &at, &size, mem, &origin, 0, &blend, ULW_ALPHA);
  SelectObject(mem, old);
  DeleteDC(mem);
  ReleaseDC(nullptr, screen);
  // the system owns the region once set
  HRGN shape = nullptr;
  for (size_t i = 0; i < dragImageShape.size(); i++) {
    const RECT& s = dragImageShape[i];
    const int d = 2 * dragImageRadius[i];
    HRGN part = CreateRoundRectRgn(s.left, s.top, s.right + 1, s.bottom + 1, d, d);
    if (!shape) {
      shape = part;
    } else {
      CombineRgn(shape, shape, part, RGN_OR);
      DeleteObject(part);
    }
  }
  SetWindowRgn(dragImageWindow, shape, FALSE);
  followDragImage(cursor);
}

void WebView::showDragImage() const {
  // a drag starts: no picture yet, until the page takes one - the first time the cursor is away
  dragImage = {};
  if (!dragImageWindow) {
    static std::once_flag registered;
    std::call_once(registered, [] {
      WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)};
      wc.hInstance = gInstance;
      wc.lpfnWndProc = DefWindowProcW;
      wc.lpszClassName = cnDragImage;
      RegisterClassExW(&wc);
    });
    dragImageWindow = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
                                      cnDragImage, L"", WS_POPUP, 0, 0, 0, 0, hWnd, nullptr, gInstance, nullptr);
    // a drop target needs OLE on the thread; COM's apartment is already this one's
    OleInitialize(nullptr);
    if (dragImageWindow) RegisterDragDrop(dragImageWindow, Make<DragImageTarget>().Get());
    dragImageTarget = false;
  }
  dragImageReleased = false;
  dragImageAway = false;
  dragImageTracking = true;
  if (!dragImageHook) {
    dragImageOwner = this;
    dragImageHook = SetWindowsHookExW(WH_MOUSE_LL, onDragImageMouse, gInstance, 0);
  }
  SetTimer(hWnd, DRAG_IMAGE_TIMER, DRAG_IMAGE_POLL_MS, nullptr);
  if (POINT cursor{}; GetCursorPos(&cursor)) followDragImage(cursor);
}

void WebView::hideDragImage() const {
  KillTimer(hWnd, DRAG_IMAGE_TIMER);
  dragImageTracking = false;
  if (dragImageHook) {
    UnhookWindowsHookEx(dragImageHook);
    dragImageHook = nullptr;
    if (dragImageOwner == this) dragImageOwner = nullptr;
  }
  if (dragImageWindow) {
    ShowWindow(dragImageWindow, SW_HIDE);
    if (dragImageTarget) {
      dragImageTarget = false;
      SetWindowLongPtrW(dragImageWindow, GWL_EXSTYLE, GetWindowLongPtrW(dragImageWindow, GWL_EXSTYLE) | WS_EX_TRANSPARENT);
    }
  }
  dragImage = {};
}
