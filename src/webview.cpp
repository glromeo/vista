#include "webview.h"
#include "logger.h"
#include <filesystem>
#include <functional>
#include <mutex>
#include <shlwapi.h>
#include <string>
#include <wrl.h>

using namespace Microsoft::WRL;

void WebView::initProcessContext() {
  static bool initialized = false;
  if (!initialized) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    initialized = true;
  }
}

// WM_TASK is ignored until the view is ready; onReady() signals again to flush anything queued before that
#define SIGNAL_TASKS() if (HWND h = hWnd) PostMessageW(h, WM_TASK, 0, 0)

template <typename FN>
struct FNTask : Task {
  FN fn;
  FNTask(FN &&f) : fn(std::move(f)) {}
  void run() override { fn(); }
};

WebView::WebView(Options opts) : opts(std::move(opts)), env(nullptr), ctrl(nullptr), view(nullptr) {
  initProcessContext();

  this->opts.webRoot = std::filesystem::absolute(this->opts.webRoot).wstring();

  uiThread = std::thread([this]() {
    uiThreadId = GetCurrentThreadId();

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
      logger.error("CoInitializeEx failed");
      closed = true;
      return;
    }
    logger.debug("UI thread started, COM initialized");
    atexit([] { CoUninitialize(); });

    CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        nullptr,
        nullptr,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT, ICoreWebView2Environment *environment) -> HRESULT {
              int nWidth = this->opts.width;
              int nHeight = this->opts.height;
              HWND hwnd = createWindow(nWidth, nHeight);
              if (!hwnd) {
                logger.error("CreateWindow failed");
                closed = true;
                PostQuitMessage(0);
                return E_FAIL;
              }
              hWnd = hwnd;
              logger.info("Window created: {}x{}", nWidth, nHeight);
              ShowWindow(hwnd, SW_SHOW);
              (env = environment)->CreateCoreWebView2Controller(
                  hwnd,
                  Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                      [this](HRESULT result, ICoreWebView2Controller *controller) -> HRESULT {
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
  HWND h = hWnd;
  for (int i = 0; !h; h = hWnd) {
    if (closed || i++ >= 1000) {
      throw std::runtime_error("WebView not properly initialized");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  PostMessageW(h, msg, wp, lp);
}

template <typename FN>
void WebView::postTask(FN &&fn) {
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
  if (!uiThread.joinable()) return;
  if (!closed) postWndMsg(WM_CLOSE, 0, 0);
  join();
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Message Loop Callbacks
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////


void WebView::onReady() const {
  wil::com_ptr<ICoreWebView2Settings> settings;
  view->get_Settings(&settings);
  settings->put_IsScriptEnabled(TRUE);
  settings->put_AreDefaultScriptDialogsEnabled(TRUE);
  settings->put_IsWebMessageEnabled(TRUE);

  // Use virtual host mapping for serving local files
  wil::com_ptr<ICoreWebView2_3> ext = view.try_query<ICoreWebView2_3>();
  if (ext) {
    setupWebResources(ext);
    setupWebInterop(ext);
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
