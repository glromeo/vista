#pragma once
#include <array>
#include <atomic>
#include <dcomp.h>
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
#include "capture.h"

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
// While a drag image shows: it follows the cursor, which the mouse hook sees move only with input -
// not with SetCursorPos - and goes once the button is up, whether or not the page says so
constexpr UINT DRAG_IMAGE_POLL_MS = 10;
constexpr UINT_PTR DRAG_IMAGE_TIMER = 4;
// How long a panel no window shows waits for one to take it - a tab torn off into a window still
// opening, a window reloading - before it is closed
constexpr UINT PANEL_GRACE_MS = 10000;
constexpr UINT_PTR PANEL_TIMER = 5;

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
  // Non-empty: a panel - a page shown in a dock panel of the app's windows, over the place their page
  // keeps for it, rather than in a window of its own - by this id, unique in the process. It moves
  // between windows live: reparented, never reloaded. See panel.cpp
  std::wstring panel;
};

inline bool operator==(const RECT& a, const RECT& b) {
  return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// Where a window's page wants one of its panels: in CSS px of its viewport, and whether it shows
struct PanelPlace {
  std::wstring id;
  double x, y, width, height;
  bool visible;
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

  // 1, 2, ... in order of creation: how the REPL names windows; panels count from 101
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

public:
  // A copy of the registry: every live window, in order of creation - panels too
  static std::vector<WebView*> windows();

private:
  // Owned by the registry until joinAll(), as a window opened from JS is
  static void adopt(std::unique_ptr<WebView> window);
  void postWndMsg(UINT msg, WPARAM wp, LPARAM lp);

  void setupWebResources(wil::com_ptr<ICoreWebView2_3> ext) const;
  void setupResourceHandler() const;
  void setupWebInterop(wil::com_ptr<ICoreWebView2_3> ext) const;
  // UI thread: chrome.vista's script is in place for the documents to come - until it is, a navigation
  // waits in pendingUrl, or its page would have no bridge
  mutable bool interopReady = false;
  mutable std::optional<std::wstring> pendingUrl;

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

  // A dragged dock tab where the page can't draw it. The page draws the tab under the cursor itself;
  // a picture of it, taken as the drag starts, takes over wherever the window would cut that - the
  // cursor off the window, or near enough its edge - shown solid (Chromium draws an HTML5 drag image
  // translucent, faded at the edges) in a window of its own that follows the cursor. Layered and
  // transparent, that window isn't hit-tested, so the drop goes to what is under the cursor; but over
  // no window of this app - the desktop, another application, which refuse the drop, showing the
  // no-drop cursor though the tab tears off there - it is hit-tested and takes the drop as a move
  mutable Vista::ScreenBitmap dragImage;      // UI thread, as all of these
  mutable POINT dragImageAt{};                // where the cursor is on the picture, px
  mutable int dragImageRadius = 0;            // its corners', px
  mutable HWND dragImageWindow = nullptr;
  mutable HHOOK dragImageHook = nullptr;      // WH_MOUSE_LL, during the drag
  mutable bool dragImageDragging = false;     // between showDragImage() and hideDragImage()
  mutable bool dragImageReleased = false;     // the button is up: the drag is over, though the page hasn't said so
  mutable bool dragImageAway = false;         // the picture shows rather than the page's tab, as last told to the page
  mutable bool dragImageTarget = false;       // hit-tested, the drop target
  // a drag starts: the cursor is followed, the page told {type: "dragImageAway", payload: {away}} as the
  // picture takes over from its tab and back
  void showDragImage() const;
  void hideDragImage() const;
  // the picture: the rect and the cursor on it (`atX`, `atY`) in CSS px of the viewport, its corners'
  // `radius` in CSS px
  void takeDragImage(double x, double y, double width, double height, double atX, double atY, double radius) const;
  void applyDragImage() const;               // into its window
  void followDragImage(POINT cursor) const;  // at the cursor, shown while away
  void targetDragImage(bool target) const;
  void checkDragImage() const;               // DRAG_IMAGE_TIMER
  static LRESULT CALLBACK onDragImageMouse(int code, WPARAM wParam, LPARAM lParam);
  void checkSnap() const;  // SNAP_TIMER: closes the flyout once the pointer is off it and the button

  // --- panels (panel.cpp) ---
  bool isPanel() const { return !opts.panel.empty(); }
  // A panel's: the hidden window it waits in while no window shows it, created with it
  HWND holder = nullptr;
  // A panel's, guarded by panelMutex: the window showing it - null while it waits - where in that
  // window's client area (physical px), and whether its page wants it shown
  WebView* panelHost = nullptr;
  RECT panelRect{};
  bool panelWanted = false;
  // A panel's, on its own UI thread: what was last applied
  std::vector<RECT> panelCut;
  HWND createPanelWindow(int nWidth, int nHeight);
  static LRESULT CALLBACK PanelProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
  // the panel with that id, if one is open
  static WebView* panelOf(const std::wstring& id);
  // on the panel's own UI thread: into `parent` at `rect`, cut by `cut` (its own coordinates) - or,
  // `parent` null, into its holder to wait
  void applyPanel(HWND parent, RECT rect, bool visible, bool throttled, std::vector<RECT> cut);
  void parkPanel();
  void snapshotPanel(WebView* host) const;
  // A window's, on its UI thread: its panels are held - hidden, a picture of each shown by the page
  // instead - while a drag is over the window, so that the page's drop overlays show; and the
  // rects (client px) its page draws over them, which are cut out of them
  mutable bool holding = false;
  mutable std::vector<RECT> occluders;
  void mountPanel(const std::wstring& panelId, const std::wstring& url) const;
  void placePanels(const std::vector<PanelPlace>& places) const;
  void releasePanel(const std::wstring& panelId) const;
  void destroyPanel(const std::wstring& panelId) const;
  void occludePanels(const std::vector<RECT>& rects) const;
  void holdPanels(bool hold) const;
  // the panels this window shows - all of them let go, when it is reloaded or destroyed
  std::vector<WebView*> panels() const;
  void releasePanels(bool now) const;
  void syncPanel(WebView* panel) const;
  // A message for the page, from any thread
  void postJson(std::wstring json) const;
  // A panel's host, now
  WebView* panelHostNow() const;

  // A window moved by its title bar over another, which it may dock into (a window of tabs torn off,
  // say): told to that one, which shows where it would dock; on release, it takes the window's panels
  mutable bool dockable = false;          // UI thread: the page said its window docks into others
  mutable WebView* dragOver = nullptr;    // UI thread: the window under the cursor, as last told
  mutable WebView* tabOver = nullptr;     // UI thread: the window under a dragged tab, holding its panels
  void trackWindowDrag(bool drop) const;
  void trackTabDrag(HWND under, bool done) const;

  // --- popup windows (popup.cpp) ---
  // What the page opened with window.open("about:blank", "vista-popup:<name>"): a frameless, transparent
  // window that never activates, owned by the page's window, holding the WebView the request was given -
  // so its document is the opener's to fill. The WebView is visually hosted - drawn into a DirectComposition
  // visual of that window, its mouse input sent to it from there - so it has no window of its own to take
  // the focus when clicked. UI thread, as all of these
  struct Popup {
    std::wstring name;
    HWND hwnd = nullptr;   // draws, the mouse going through it
    HWND input = nullptr;  // over the content, owned by hwnd: takes the mouse for the WebView
    wil::com_ptr<ICoreWebView2CompositionController> comp;
    wil::com_ptr<ICoreWebView2Controller> ctrl;
    wil::com_ptr<ICoreWebView2> view;
    wil::com_ptr<IDCompositionDevice> dcomp;
    wil::com_ptr<IDCompositionTarget> target;
    wil::com_ptr<IDCompositionVisual> visual;
    // the drags over the content - a dock tab - forwarded to the WebView: visually hosted, it gets none itself
    wil::com_ptr<IDropTarget> drop;
    bool shown = false;
    bool tracking = false;  // TrackMouseEvent armed, for the WM_MOUSELEAVE the WebView is told of
    int clicks = 1;         // the press's click count: 2 for a double click's, and for its release
  };
  static LRESULT CALLBACK PopupProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
  mutable std::vector<std::unique_ptr<Popup>> popups;
  void setupPopups() const;
  void openPopup(std::wstring name, wil::com_ptr<ICoreWebView2NewWindowRequestedEventArgs> request) const;
  Popup* popupNamed(const std::wstring& name) const;
  // `rect` [x, y, width, height] in CSS px of the viewport; none hides it
  // x, y, width, height of the content, in CSS px of the view; then the bleed: the room all round it the
  // window has too, for its shadow, that the mouse goes through
  // `raise` brings it over the popups shown before it, as its first show does - a float pressed
  void placePopup(const std::wstring& name, std::optional<std::array<double, 5>> rect, bool raise = false) const;
  void hidePopups() const;
  // the keyboard to that popup's page - the focus, its window activated - or, with none, back to this page
  void focusPopup(const std::optional<std::wstring>& name) const;
  void giveKeyboardBack() const;
  void destroyPopup(const std::wstring& name) const;
  void destroyPopups() const;
  HWND popupOwner() const;
  // The window a popup window of this process - its drawing window or its input window - is owned by,
  // through its owners; any other window as it is. A float's window is its page's, for a dragged tab
  static HWND ownerOfPopup(HWND window);
  // CSS px of the viewport to physical px
  double cssScale() const;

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
  int windowId() const { return id; }
  bool isPanelWindow() const { return isPanel(); }
  bool isClosed() const { return closed; }
  HWND hostHwnd() const { return hWnd; }

  // Blocks until every window - including those opened from JS meanwhile - has closed
  static void joinAll();
  // Closes every window without asking their pages, and any still being created as it appears
  static void quitAll();
  // Chromium switches for the browser process, e.g. L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb".
  // Process-wide - every window shares one browser process, whose environments must agree on them -
  // so set it before the first window; WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS adds to it
  static void setBrowserArguments(std::wstring args);
};
