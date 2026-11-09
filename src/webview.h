#pragma once
#include <atomic>
#include <dwmapi.h>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>
#include <wil/com.h>
#include "WebView2.h"

enum {
  WM_READY = WM_APP + 1,
  WM_TASK,
};

// How long a page asked before its window closes may take to close it, before it is closed anyway
constexpr UINT CLOSE_TIMEOUT_MS = 3000;
constexpr UINT_PTR CLOSE_TIMER = 1;
// How long a new window stays hidden, waiting for its page, before it is shown anyway
constexpr UINT SHOW_TIMEOUT_MS = 2000;
constexpr UINT_PTR SHOW_TIMER = 2;
// How often unsnap() checks whether the pointer has left the Snap Layouts flyout and the button
constexpr UINT SNAP_POLL_MS = 100;
constexpr UINT_PTR SNAP_TIMER = 3;

// A window's normal (restored) rect in physical pixels, and whether it is maximized - what
// Get/SetWindowPlacement keep, so a maximized window restores to the size it had
struct Placement {
  int x;
  int y;
  int width;
  int height;
  bool maximized;
};

struct Options {
  int width = 900;
  int height = 750;
  int x = CW_USEDEFAULT;  // Window position in physical pixels; the system picks one by default
  int y = CW_USEDEFAULT;
  std::wstring webRoot = L"web";  // Path to web content directory (relative to working directory or absolute)
  std::wstring state = L"null";   // JSON handed to the page as chrome.vista.state
  std::optional<Placement> placement;  // Overrides x, y, width and height - unless it is on no monitor
  // Non-empty: serves the REPL as \\.\pipe\vista-<repl>, through which an agent drives every window as
  // DevTools would - see docs/repl.md and vistactl. Once per process: windows created before it are left out
  std::wstring repl;
};

struct Task {
  virtual ~Task() = default;
  virtual void run() = 0;
};

// What the REPL keeps of a window: its console and network logs, the uids of its last snapshot - repl.cpp
struct DevTools;

struct DragInfo {
  int startX;
  int startY;
  RECT startRect;
};

class WebView {
  friend class REPL;

  // 1, 2, ... in order of creation: how the REPL names windows
  const int id;
  // The REPL's, if it was started by the time this window was created; set once, in the constructor
  std::shared_ptr<DevTools> devtools;

  std::thread uiThread;
  DWORD uiThreadId;

  std::mutex taskMutex;
  std::queue<std::unique_ptr<Task>> taskQueue;

  Options opts;

  void initProcessContext();
  HWND createWindow(int nWidth, int nHeight);
  std::atomic<HWND> hWnd{nullptr};  // Written on UI thread, read from any thread
  std::atomic<bool> closed{false};  // Set once the window is destroyed (or never created)
  mutable std::atomic<bool> forceClose{false};  // Close without asking the page: its own close(), quit, the destructor
  mutable bool asksBeforeClose = false;  // UI thread: the page registered chrome.vista.onClose
  mutable bool maximized = false;        // UI thread: as last reported to the page
  mutable bool shown = false;            // UI thread: the window has been shown once
  static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

  wil::com_ptr<ICoreWebView2Environment> env;
  wil::com_ptr<ICoreWebView2Controller> ctrl;
  wil::com_ptr<ICoreWebView2> view;

  int borderSize = 8;  // Cached border size for resize areas

  void onReady() const;
  void onResize() const;
  void onJsonWebMessage(const wchar_t* json) const;
  void onTextWebMessage(const wchar_t* text) const;
  void onClose();

  template <typename FN>
  void postTask(FN&& fn);
  void post(std::function<void()> fn);  // postTask, for code outside webview.cpp
  void processTasks();

  // A copy of the registry: every live window, in order of creation
  static std::vector<WebView*> windows();
  // Owned by the registry until joinAll(), as a window opened from JS is
  static void adopt(std::unique_ptr<WebView> window);
  void postWndMsg(UINT msg, WPARAM wp, LPARAM lp);

  void setupWebResources(wil::com_ptr<ICoreWebView2_3> ext) const;
  void setupResourceHandler() const;
  void setupWebInterop(wil::com_ptr<ICoreWebView2_3> ext) const;

  mutable std::unique_ptr<DragInfo> dragInfo;
  void dragStart(int startX, int startY) const;
  void dragMove(int startX, int startY) const;

  // Snap Layouts, opened as Win+Z opens it: the flyout takes the foreground and stays up, unlike the
  // one a native maximize button shows on hover, until unsnap() sees the pointer off it and the button
  mutable ULONGLONG snapAt = 0;  // UI thread: when snap() pressed Win+Z, 0 once unsnap() is done
  mutable RECT snapButton{};     // UI thread: the button, in screen px - where the pointer may go back to
  void snap() const;
  // `button` in CSS px of the viewport, empty for none
  void unsnap(double x, double y, double width, double height) const;
  void checkSnap() const;  // SNAP_TIMER: closes the flyout once the pointer is off it and the button

  // Opens another window at the cursor - or at `placement` - owned by the registry until joinAll()
  void open(int width, int height, std::wstring state, std::wstring url, std::optional<Placement> placement) const;

  // Sends the window's placement to the page as {type: "placement", payload}
  void postPlacement() const;
  // False, and nothing done, for a placement on no monitor
  bool applyPlacement(const Placement& placement) const;
  // Shows the window the first time - at Options::placement if any - once its page has loaded
  // or placed it, so it neither flashes blank nor jumps to a saved placement; no-op afterwards
  void show() const;

public:
  explicit WebView(Options opts = {});
  ~WebView();
  void navigateTo(const std::wstring& url);
  void join();
  void close();

  // Blocks until every window - including those opened from JS meanwhile - has closed
  static void joinAll();
  // Closes every window without asking their pages, and any still being created as it appears
  static void quitAll();
  // Chromium switches for the browser process, e.g. L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb".
  // Process-wide - every window shares one browser process, whose environments must agree on them -
  // so set it before the first window; WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS adds to it
  static void setBrowserArguments(std::wstring args);
};
