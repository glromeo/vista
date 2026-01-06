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

void WebView::initProcessContext() {
  static bool initialized = false;
  if (!initialized) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    initialized = true;
  }
}

#define SIGNAL_TASKS() if (view) PostMessageW(hWnd, WM_TASK, 0, 0)

template <typename FN>
struct FNTask : Task {
  FN fn;
  FNTask(FN&& f) : fn(std::move(f)) {}
  void run() override { fn(); }
};

WebView::WebView(Options opts) : opts(opts), hWnd(nullptr), env(nullptr), ctrl(nullptr), view(nullptr) {
  initProcessContext();

  uiThread = std::thread([this]() {
    uiThreadId = GetCurrentThreadId();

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
          hWnd = createWindow(nWidth, nHeight);
          if (!hWnd) {
            logger.error("CreateWindow failed");
            return E_FAIL;
          }
          logger.info("Window created: {}x{} ({})", nWidth, nHeight, floating ? "floating" : "normal");
          ShowWindow(hWnd, SW_SHOW);
          (env = environment)->CreateCoreWebView2Controller(
            hWnd,
            Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
              [this](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                if (controller) {
                  (ctrl = controller)->get_CoreWebView2(&view);
                  logger.info("WebView2 controller created successfully");
                  PostMessageW(hWnd, WM_READY, 0, 0);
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
              if (type == "window:dragstart") {
                if (doc.HasMember("payload")) {
                  const auto& payload = doc["payload"];
                  if (payload.HasMember("startX") && payload.HasMember("startY")) {
                    dragStart(payload["startX"].GetInt(), payload["startY"].GetInt());
                  }
                }
              } else if (type == "window:drag") {
                if (dragInfo && doc.HasMember("payload")) {
                  const auto& payload = doc["payload"];
                  if (payload.HasMember("x") && payload.HasMember("y")) {
                    dragMove(payload["x"].GetInt(), payload["y"].GetInt());
                  }
                }
              } else if (type == "window:dragend") {
                dragInfo.reset();
              } else if (type == "window:minimize") {
                ShowWindow(hWnd, SW_MINIMIZE);
              } else if (type == "window:maximize") {
                ShowWindow(hWnd, SW_MAXIMIZE);
              } else if (type == "window:restore") {
                ShowWindow(hWnd, SW_RESTORE);
              } else if (type == "window:close") {
                PostMessageW(hWnd, WM_CLOSE, 0, 0);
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
