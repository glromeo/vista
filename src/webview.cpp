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

static constexpr LPCWSTR cnVistaWindow = L"VistaWindow";

static HINSTANCE gInstance = GetModuleHandle(nullptr);

void WebView::initProcessContext() {
  static bool initialized = false;
  if (!initialized) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    initialized = true;
  }
}

enum {
  WM_READY = WM_APP + 1,
  WM_TASK,
};

#define SIGNAL_TASKS() if (view) PostMessageW(hWnd, WM_TASK, 0, 0)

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
    wc.lpfnWndProc = +[](HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT {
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
            NCCALCSIZE_PARAMS* pParams = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
            pParams->rgrc[0].top += 2;
            pParams->rgrc[0].right -= 2;
            pParams->rgrc[0].bottom -= 2;
            pParams->rgrc[0].left += 2;
            return 0;
          }
          break;
        case WM_GETMINMAXINFO:
          if (self && self->opts.floating) {
            MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            HMONITOR hMonitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi = {sizeof(MONITORINFO)};

            if (GetMonitorInfo(hMonitor, &mi)) {
              mmi->ptMaxPosition.x = mi.rcWork.left - 2;
              mmi->ptMaxPosition.y = mi.rcWork.top - 2;
              mmi->ptMaxSize.x = mi.rcWork.right - mi.rcWork.left + 4;
              mmi->ptMaxSize.y = mi.rcWork.bottom - mi.rcWork.top + 4;
            }
          }
          break;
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
    };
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
    style &= ~(WS_CAPTION | WS_SYSMENU);
    style |= WS_THICKFRAME;
    SetWindowLong(hWnd, GWL_STYLE, style);
    SetWindowPos(hWnd, nullptr, 0, 0, nWidth, nHeight, SWP_FRAMECHANGED | SWP_NOMOVE);
  }

  return hWnd;
}

template <typename FN>
struct FNTask : Task {
  FN fn;
  FNTask(FN&& f) : fn(std::move(f)) {}
  void run() override { fn(); }
};

WebView::WebView(Options opts) : opts(opts), hWnd(nullptr), env(nullptr), ctrl(nullptr), view(nullptr) {
  initProcessContext();

  this->uiThread = std::thread([this]() {
    this->uiThreadId = GetCurrentThreadId();

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
      logger.error("CoInitializeEx failed");
      return;
    }
    logger.debug("UI thread started, COM initialized");
    atexit([] { CoUninitialize(); });

    CreateCoreWebView2EnvironmentWithOptions(
      nullptr,
      nullptr,
      nullptr,
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [this](HRESULT, ICoreWebView2Environment* environment) -> HRESULT {
          bool floating = this->opts.floating;
          int nWidth = floating ? 1200 : 800;
          int nHeight = floating ? 800 : 600;
          this->hWnd = this->createWindow(nWidth, nHeight);
          if (!this->hWnd) {
            logger.error("CreateWindow failed");
            return E_FAIL;
          }
          logger.info("Window created: {}x{} ({})", nWidth, nHeight, floating ? "floating" : "normal");
          ShowWindow(this->hWnd, SW_SHOW);
          (env = environment)->CreateCoreWebView2Controller(
            this->hWnd,
            Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
              [this](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                if (controller) {
                  (ctrl = controller)->get_CoreWebView2(&view);
                  logger.info("WebView2 controller created successfully");
                  PostMessageW(this->hWnd, WM_READY, 0, 0);
                } else {
                  logger.error("WebView2 controller creation failed: {:#x}", static_cast<unsigned>(result));
                }
                return S_OK;
              }).Get()
          );
          return S_OK;
        }).Get()
    );

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }
  });
}

WebView::~WebView() {
  close();
}

void WebView::postWndMsg(UINT msg, WPARAM wp, LPARAM lp) {
  if (!hWnd) {
    int i = 0;
    do {
      if (i++ < 1000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      } else {
        throw std::runtime_error("WebView not properly initialized");
      }
    } while (!hWnd);
  }
  PostMessageW(hWnd, msg, wp, lp);
}

template <typename FN>
void WebView::postTask(FN&& fn) {
  auto task = std::make_unique<FNTask<FN>>(std::forward<FN>(fn));
  {
    std::lock_guard lock(taskMutex);
    taskQueue.push(std::move(task));
  }
  SIGNAL_TASKS();
}

void WebView::processTasks() {
  std::queue<std::unique_ptr<Task>> tasks;
  {
    std::lock_guard lock(taskMutex);
    std::swap(tasks, taskQueue);
  }
  while (!tasks.empty()) {
    tasks.front()->run();
    tasks.pop();
  }
}

void WebView::navigateTo(const std::wstring& url) {
  if (url.ends_with('/')) {
    return navigateTo(url + L"index.html");
  }
  postTask([this, url] {
    view->Navigate(url.c_str());
  });
}

void WebView::join() {
  if (uiThread.joinable()) uiThread.join();
}

void WebView::close() {
  postWndMsg(WM_CLOSE, 0, 0);
  join();
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Message Loop Callbacks
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

std::wstring normalizePath(std::wstring path) {
  std::replace(path.begin(), path.end(), L'\\', L'/');
  return path;
}

void WebView::onReady() const {
  wil::com_ptr<ICoreWebView2Settings> settings;
  view->get_Settings(&settings);
  settings->put_IsScriptEnabled(TRUE);
  settings->put_AreDefaultScriptDialogsEnabled(TRUE);
  settings->put_IsWebMessageEnabled(TRUE);

  // Use virtual host mapping for serving local files
  wil::com_ptr<ICoreWebView2_3> view3 = view.try_query<ICoreWebView2_3>();
  if (view3) {
    std::wstring webRoot = std::filesystem::absolute(opts.webRoot).wstring();
    view3->SetVirtualHostNameToFolderMapping(
      L"web.local",
      webRoot.c_str(),
      COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW
    );

    std::wstring script = L"Object.defineProperties(window.chrome.app,{";
    script += L"isFloating:{enumerable:true,value:";
    script += opts.floating ? L"true" : L"false";
    script += L"},";
    script += L"webRoot:{enumerable:true,value:\"";
    script += normalizePath(webRoot);
    script += L"\"}";
    script += L"});";
    view->AddScriptToExecuteOnDocumentCreated(script.c_str(), nullptr);

    EventRegistrationToken token;

    view->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
        [this](ICoreWebView2* webview, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
          wil::unique_cotaskmem_string msg;
          if (args->get_WebMessageAsJson(&msg) == S_OK) {
            auto txt = msg.get();
            int utf8len = WideCharToMultiByte(CP_UTF8, 0, txt, -1, nullptr, 0, nullptr, nullptr);
            std::string json(utf8len - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, txt, -1, &json[0], utf8len, nullptr, nullptr);

            rapidjson::Document doc;
            doc.Parse(json.c_str());

            if (doc.HasMember("type")) {
              const std::string_view type = doc["type"].GetString();
              if (type == "drag:on") {
                if (doc.HasMember("payload")) {
                  const auto& payload = doc["payload"];
                  if (payload.HasMember("startX") && payload.HasMember("startY")) {
                    RECT windowRect;
                    GetWindowRect(this->hWnd, &windowRect);

                    this->dragInfo = std::make_unique<DragInfo>();
                    this->dragInfo->startMouseX = payload["startX"].GetInt();
                    this->dragInfo->startMouseY = payload["startY"].GetInt();
                    this->dragInfo->startWindowRect = windowRect;

                    logger.debug(L"drag start - tracking enabled");
                  }
                }
              } else if (type == "drag:move") {
                if (this->dragInfo && doc.HasMember("payload")) {
                  const auto& payload = doc["payload"];
                  if (payload.HasMember("x") && payload.HasMember("y")) {
                    int currentX = payload["x"].GetInt();
                    int currentY = payload["y"].GetInt();

                    // Get DPI for the window
                    UINT dpi = GetDpiForWindow(this->hWnd);
                    float scale = dpi / 96.0f;

                    int deltaX = static_cast<int>((currentX - this->dragInfo->startMouseX) * scale);
                    int deltaY = static_cast<int>((currentY - this->dragInfo->startMouseY) * scale);

                    SetWindowPos(
                      this->hWnd,
                      nullptr,
                      this->dragInfo->startWindowRect.left + deltaX,
                      this->dragInfo->startWindowRect.top + deltaY,
                      0, 0,
                      SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE
                    );
                  }
                }
              } else if (type == "drag:off") {
                this->dragInfo.reset();
                logger.debug(L"drag end");
              } else if (type == "window:minimize") {
                ShowWindow(this->hWnd, SW_MINIMIZE);
                logger.debug(L"window minimized");
              } else if (type == "window:maximize") {
                if (IsZoomed(this->hWnd)) {
                  ShowWindow(this->hWnd, SW_RESTORE);
                  logger.debug(L"window restored");
                } else {
                  // Maximize with animation
                  ShowWindow(this->hWnd, SW_MAXIMIZE);
                  logger.debug(L"window maximized");
                }
              } else if (type == "window:close") {
                PostMessageW(this->hWnd, WM_CLOSE, 0, 0);
                logger.debug(L"window close requested");
              }
            }
          } else if (args->TryGetWebMessageAsString(&msg) == S_OK) {
            auto txt = msg.get();
            if (txt) {
              logger.debug(std::wstring(L"WebMessage received: ") + txt);
            }
          } else {
            webview->PostWebMessageAsJson(L"{\"type\":\"error\",\"message\":\"type error\"}");
          }
          return S_OK;
        }
      ).Get(),
      &token
    );
  }

  onResize();
  SIGNAL_TASKS();
}

void WebView::onClose() {
  if (ctrl) {
    ctrl->Close();
    ctrl.reset();
    view.reset();
    env.reset();
  }
}

void WebView::onResize() const {
  RECT bounds{};
  GetClientRect(hWnd, &bounds);
  ctrl->put_Bounds(bounds);
}
