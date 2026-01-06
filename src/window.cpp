#include "webview.h"
#include "logger.h"
#include <filesystem>
#include <functional>
#include <mutex>
#include <shlwapi.h>
#include <string>
#include <wrl.h>
#include <rapidjson/document.h>

using namespace Microsoft::WRL;

#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#define DWMWCP_ROUND 2

static constexpr LPCWSTR cnVistaWindow = L"VistaWindow";

static HINSTANCE gInstance = GetModuleHandle(nullptr);

const int GetBorderSize(HWND hWnd) {
  if (IsZoomed(hWnd)) {
    // When maximized, get the invisible border size
    RECT frame = {0, 0, 0, 0};
    AdjustWindowRectExForDpi(&frame,
                             GetWindowLong(hWnd, GWL_STYLE),
                             FALSE,
                             GetWindowLong(hWnd, GWL_EXSTYLE),
                             GetDpiForWindow(hWnd));
    return -frame.left;
  }
  return 2;
}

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
    0,
    cnVistaWindow,
    L"Vista Window",
    WS_OVERLAPPEDWINDOW,
    CW_USEDEFAULT, CW_USEDEFAULT, nWidth, nHeight,
    nullptr,
    nullptr,
    gInstance,
    this

  );
  if (!hWnd) {
    MessageBoxW(nullptr, L"Vista Window creation failed!", L"Error", MB_ICONERROR);
    return nullptr;
  }

  if (opts.floating) {
    LONG style = GetWindowLong(hWnd, GWL_STYLE);
    style &= ~WS_SYSMENU;
    // style &= ~WS_CAPTION;
    style |= WS_THICKFRAME;
    SetWindowLong(hWnd, GWL_STYLE, style);
    SetWindowPos(hWnd, nullptr, 0, 0, nWidth, nHeight, SWP_FRAMECHANGED | SWP_NOMOVE);

    MARGINS margins = {-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(hWnd, &margins);

    // Request rounded corners
    int corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hWnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
  }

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
      // For floating windows: Adjusts client area by reducing 2px on all sides
      // Creates the borderless window appearance
      if (self->opts.floating && wParam == TRUE && lParam != NULL) {
        const int borderSize = GetBorderSize(hWnd);
        NCCALCSIZE_PARAMS* pParams = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
        pParams->rgrc[0].top += borderSize;
        pParams->rgrc[0].right -= borderSize;
        pParams->rgrc[0].bottom -= borderSize;
        pParams->rgrc[0].left += borderSize;
        return 0;
      }
      break;
    // case WM_GETMINMAXINFO:
    //   if (self && self->opts.floating) {
    //       MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
    //       HMONITOR hMonitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
    //       MONITORINFO mi = {sizeof(MONITORINFO)};
    //
    //       if (GetMonitorInfo(hMonitor, &mi)) {
    //           // Get the window frame size
    //           RECT frameRect = {0, 0, 0, 0};
    //           AdjustWindowRectExForDpi(&frameRect, GetWindowLong(hWnd, GWL_STYLE),
    //                                     FALSE, GetWindowLong(hWnd, GWL_EXSTYLE),
    //                                     GetDpiForWindow(hWnd));
    //
    //           // frameRect now contains negative values for the invisible border
    //           int borderWidth = -frameRect.left;
    //           int borderHeight = -frameRect.top;
    //
    //           mmi->ptMaxPosition.x = mi.rcWork.left - borderWidth;
    //           mmi->ptMaxPosition.y = mi.rcWork.top - borderHeight;
    //           // mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left + (borderWidth * 2);
    //           // mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top + (borderHeight * 2);
    //       }
    //   }
    //   break;
    case WM_NCPAINT:
      // For floating windows: Suppresses non-client area painting
      // Returns 0 to prevent default frame drawing
      if (self->opts.floating) {
        return 0;
      }
      break;
    case WM_NCHITTEST:
      // For floating windows: Implements 8px resize borders on all edges
      // Returns appropriate HT* codes (HTLEFT, HTRIGHT, HTTOP, HTBOTTOM, corners) for window resizing
      if (self->opts.floating) {
        const int borderWidth = 8;
        POINTS mousePos = MAKEPOINTS(lParam);
        POINT clientMousePos = {mousePos.x, mousePos.y};
        ScreenToClient(hWnd, &clientMousePos);
        RECT windowRect;
        GetClientRect(hWnd, &windowRect);

        if (clientMousePos.y >= windowRect.bottom - borderWidth) {
          if (clientMousePos.x <= borderWidth)
            return HTBOTTOMLEFT;
          else if (clientMousePos.x >= windowRect.right - borderWidth)
            return HTBOTTOMRIGHT;
          else
            return HTBOTTOM;
        } else if (clientMousePos.y <= borderWidth) {
          if (clientMousePos.x <= borderWidth)
            return HTTOPLEFT;
          else if (clientMousePos.x >= windowRect.right - borderWidth)
            return HTTOPRIGHT;
          else
            return HTTOP;
        } else if (clientMousePos.x <= borderWidth) {
          return HTLEFT;
        } else if (clientMousePos.x >= windowRect.right - borderWidth) {
          return HTRIGHT;
        }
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
    case WM_DPICHANGED:
    case WM_SIZE:
      // Triggers onResize() to update WebView2 bounds
      // Ensures WebView2 fills the client area
      if (self->ctrl) {
        self->onResize();
      }
      return TRUE;
    case WM_DESTROY:
      // Posts quit message to exit message loop
      // Calls onClose() to clean up WebView2 resources
      PostQuitMessage(0);
      self->onClose();
      return TRUE;
  }
  return DefWindowProcW(hWnd, msg, wParam, lParam);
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