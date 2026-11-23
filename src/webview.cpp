#include "webview.h"
#include "logger.h"
#include "repl.h"
#include <WebView2EnvironmentOptions.h>
#include <algorithm>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <shlwapi.h>
#include <string>
#include <vector>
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

// Every live WebView, so joinAll() can wait for windows opened from JS; those it also owns
static std::mutex registryMutex;
static std::vector<WebView *> registry;
static std::vector<std::unique_ptr<WebView>> owned;
// Set by quitAll(), so a window still being created closes as soon as it exists
static std::atomic<bool> quitting{false};
// See setBrowserArguments(); read by every window's UI thread, so set before the first one
static std::wstring browserArguments;
static std::atomic<int> nextId{1};
// panels count apart, so the windows keep their numbers whatever panels open meanwhile
static std::atomic<int> nextPanelId{101};

void WebView::setBrowserArguments(std::wstring args) {
  browserArguments = std::move(args);
}

std::vector<WebView *> WebView::windows() {
  std::lock_guard lock(registryMutex);
  return registry;
}

void WebView::adopt(std::unique_ptr<WebView> window) {
  std::lock_guard lock(registryMutex);
  owned.push_back(std::move(window));
}

WebView::WebView(Options opts) : id(opts.panel.empty() ? nextId++ : nextPanelId++), opts(std::move(opts)), env(nullptr), ctrl(nullptr), view(nullptr) {
  initProcessContext();
  if (!this->opts.repl.empty()) REPL::start(this->opts.repl);
  devtools = REPL::attachable();
  {
    std::lock_guard lock(registryMutex);
    registry.push_back(this);
  }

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

    auto options = Make<CoreWebView2EnvironmentOptions>();
    if (!browserArguments.empty()) {
      options->put_AdditionalBrowserArguments(browserArguments.c_str());
    }

    CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        nullptr,
        options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment *environment) -> HRESULT {
              if (!environment) {
                // e.g. browser arguments differing from those of the browser process already running
                logger.error("WebView2 environment creation failed: {:#x}", static_cast<unsigned>(result));
                closed = true;
                PostQuitMessage(0);
                return S_OK;
              }
              int nWidth = this->opts.width;
              int nHeight = this->opts.height;
              HWND hwnd = isPanel() ? createPanelWindow(nWidth, nHeight) : createWindow(nWidth, nHeight);
              if (!hwnd) {
                logger.error("CreateWindow failed");
                closed = true;
                PostQuitMessage(0);
                return E_FAIL;
              }
              hWnd = hwnd;
              if (quitting) {
                // quitAll() ran while this window was on its way
                DestroyWindow(hwnd);
                return S_OK;
              }
              logger.info("Window created: {}x{}", nWidth, nHeight);
              // hidden until its page has loaded or placed it - see show(); a panel, until a window places it
              if (!isPanel()) SetTimer(hwnd, SHOW_TIMER, SHOW_TIMEOUT_MS, nullptr);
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
  if (devtools) REPL::detach(this);
  close();
  std::lock_guard lock(registryMutex);
  std::erase(registry, this);
}

void WebView::joinAll() {
  for (;;) {
    WebView *next = nullptr;
    {
      std::lock_guard lock(registryMutex);
      for (auto *view : registry) {
        if (view->uiThread.joinable()) {
          next = view;
          break;
        }
      }
    }
    if (!next) break;
    next->join();
  }
  std::vector<std::unique_ptr<WebView>> done;
  {
    std::lock_guard lock(registryMutex);
    std::swap(done, owned);
  }
  // destroyed outside the lock: the destructor takes it to unregister
  done.clear();
}

void WebView::quitAll() {
  quitting = true;
  std::lock_guard lock(registryMutex);
  for (auto *view : registry) {
    view->forceClose = true;
    if (HWND h = view->hWnd; h && !view->closed) PostMessageW(h, WM_CLOSE, 0, 0);
  }
}

void WebView::open(int width, int height, std::wstring state, std::wstring url, std::optional<Placement> placement) const {
  // CSS pixels to physical ones; by default the size of this window
  const float scale = GetDpiForWindow(hWnd) / 96.0f;
  RECT rect{};
  GetWindowRect(hWnd, &rect);
  const int w = width > 0 ? static_cast<int>(width * scale) : rect.right - rect.left;
  const int h = height > 0 ? static_cast<int>(height * scale) : rect.bottom - rect.top;

  // at the cursor - not the page's drag coordinates, which a drop outside the window may not report -
  // with the cursor over the new window's title bar
  POINT cursor{};
  GetCursorPos(&cursor);
  // all of it on the cursor's screen: dropped near an edge, it would hang off it, maybe its title
  // bar too
  MONITORINFO monitor{sizeof monitor};
  GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST), &monitor);
  const RECT &work = monitor.rcWork;
  const int fitW = std::min<int>(w, work.right - work.left), fitH = std::min<int>(h, work.bottom - work.top);
  const int x = std::clamp<int>(cursor.x - static_cast<int>(48 * scale), work.left, work.right - fitW);
  const int y = std::clamp<int>(cursor.y - static_cast<int>(16 * scale), work.top, work.bottom - fitH);

  if (url.empty()) {
    wil::unique_cotaskmem_string source;
    view->get_Source(&source);
    url = source.get();
  }

  auto window = std::make_unique<WebView>(Options{
      .width = fitW,
      .height = fitH,
      .x = x,
      .y = y,
      .webRoot = opts.webRoot,
      .state = std::move(state),
      .placement = placement,
  });
  logger.info(L"Opening window: " + url);
  window->navigateTo(url);
  adopt(std::move(window));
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

void WebView::post(std::function<void()> fn) {
  postTask(std::move(fn));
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
    if (interopReady) view->Navigate(url.c_str());
    else pendingUrl = url;
  });
}

void WebView::join() {
  if (uiThread.joinable()) uiThread.join();
}

void WebView::close() {
  if (!uiThread.joinable()) return;
  forceClose = true;
  if (!closed) postWndMsg(WM_CLOSE, 0, 0);
  join();
}

void WebView::postPlacement() const {
  if (!view) return;
  WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)};
  if (!GetWindowPlacement(hWnd, &wp)) return;
  const RECT &r = wp.rcNormalPosition;
  maximized = IsZoomed(hWnd);
  const std::wstring json = std::format(
      L"{{\"type\":\"placement\",\"payload\":{{\"x\":{},\"y\":{},\"width\":{},\"height\":{},\"maximized\":{}}}}}",
      r.left, r.top, r.right - r.left, r.bottom - r.top, maximized ? L"true" : L"false");
  view->PostWebMessageAsJson(json.c_str());
}

bool WebView::applyPlacement(const Placement &placement) const {
  RECT rect{placement.x, placement.y, placement.x + placement.width, placement.y + placement.height};
  // a placement saved on a screen that is gone would put the window where nobody can see it
  if (placement.width <= 0 || placement.height <= 0 || !MonitorFromRect(&rect, MONITOR_DEFAULTTONULL)) {
    logger.info("Placement is on no monitor, ignored");
    return false;
  }
  WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)};
  GetWindowPlacement(hWnd, &wp);
  wp.flags = 0;
  wp.rcNormalPosition = rect;
  wp.showCmd = placement.maximized ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
  // SetWindowPlacement shows the window as well
  if (!SetWindowPlacement(hWnd, &wp)) return false;
  shown = true;
  // a view created in a hidden window stays hidden - throttled, its page never loaded - until
  // told, and a window shown maximized gets no WM_SHOWWINDOW to tell it by
  if (ctrl) ctrl->put_IsVisible(TRUE);
  return true;
}

void WebView::show() const {
  if (isPanel()) return;
  KillTimer(hWnd, SHOW_TIMER);
  if (shown) return;
  if (!opts.placement || !applyPlacement(*opts.placement)) {
    ShowWindow(hWnd, SW_SHOW);
    if (ctrl) ctrl->put_IsVisible(TRUE);
  }
  shown = true;
  // the page may have asked where the window is before it was placed
  postPlacement();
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
  } else {
    interopReady = true;
  }
  if (devtools) REPL::attach(this);

  if (isPanel()) {
    // the window showing it marks its tab active when the panel takes the focus, and may show its title
    EventRegistrationToken token;
    auto* self = const_cast<WebView*>(this);
    const auto notify = [self](const std::wstring& type, const std::wstring& extra) {
      std::wstring json = L"{\"type\":\"" + type + L"\",\"payload\":{\"id\":\"" + self->opts.panel + L"\"" + extra + L"}}";
      if (WebView* host = self->panelHostNow()) host->postJson(std::move(json));
    };
    ctrl->add_GotFocus(Callback<ICoreWebView2FocusChangedEventHandler>([notify](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
      notify(L"panelFocus", L"");
      return S_OK;
    }).Get(), &token);
    view->add_DocumentTitleChanged(Callback<ICoreWebView2DocumentTitleChangedEventHandler>([notify](ICoreWebView2* sender, IUnknown*) -> HRESULT {
      wil::unique_cotaskmem_string title;
      sender->get_DocumentTitle(&title);
      std::wstring escaped;
      for (const wchar_t* c = title.get(); c && *c; c++) {
        if (*c == L'"' || *c == L'\\') escaped += L'\\';
        if (*c >= 0x20) escaped += *c;
      }
      notify(L"panelTitle", L",\"title\":\"" + escaped + L"\"");
      return S_OK;
    }).Get(), &token);
  } else {
    // the page's own view under its panels: kept from drawing over them
    for (HWND child = GetWindow(hWnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
      SetWindowLongPtrW(child, GWL_STYLE, GetWindowLongPtrW(child, GWL_STYLE) | WS_CLIPSIBLINGS);
    }
  }

  onResize();
  SIGNAL_TASKS();
}

void WebView::onClose() {
  destroyPopups();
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
