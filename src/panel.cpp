// Panels: pages shown in dock panels of the app's windows rather than in windows of their own.
//
// A window's page keeps a place for each panel it shows - an empty box in its layout - and says
// where it is (placePanels); the panel, a WebView of its own with its own UI thread, is a child
// window of that window, laid over the box. Docked into another window - a tab dragged there, torn
// off, a window docked into another - the panel is reparented to it, so its page carries on as it
// was: never reloaded, nothing lost. Between windows, or while its window reloads, it waits hidden
// in a window of its own (its holder), for PANEL_GRACE_MS at most.
//
// A child window is drawn over its parent's page, so whatever that page draws over a panel would
// be hidden: its drop overlays while a tab is dragged over the window - the panels are then held,
// hidden, the page showing a picture of each instead - and what it puts over them otherwise (a
// dialog, say), whose rects are cut out of the panels.
#include "webview.h"
#include "logger.h"
#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>
#include <shlwapi.h>
#include <wincrypt.h>
#include <wrl.h>

using namespace Microsoft::WRL;

static constexpr LPCWSTR cnVistaPanel = L"VistaPanel";
static constexpr LPCWSTR cnPanelHolder = L"VistaPanelHolder";

// Who shows which panel, and where: read and written from the UI threads of the windows and panels
static std::mutex panelMutex;

static std::wstring jsonString(const std::wstring& value) {
  std::wstring out = L"\"";
  for (wchar_t ch : value) {
    switch (ch) {
      case L'\\': out += L"\\\\"; break;
      case L'"': out += L"\\\""; break;
      case L'\n': out += L"\\n"; break;
      case L'\r': out += L"\\r"; break;
      case L'\t': out += L"\\t"; break;
      default:
        if (ch < 0x20) out += std::format(L"\\u{:04x}", static_cast<unsigned>(ch));
        else out += ch;
    }
  }
  return out + L"\"";
}

void WebView::postJson(std::wstring json) const {
  auto* self = const_cast<WebView*>(this);
  if (self->closed) return;
  self->post([self, json = std::move(json)] {
    if (self->view) self->view->PostWebMessageAsJson(json.c_str());
  });
}

HWND WebView::createPanelWindow(int nWidth, int nHeight) {
  static std::once_flag registered;
  std::call_once(registered, [] {
    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)};
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = WebView::PanelProc;
    wc.lpszClassName = cnVistaPanel;
    RegisterClassExW(&wc);
    WNDCLASSEXW holderClass = {sizeof(WNDCLASSEXW)};
    holderClass.hInstance = GetModuleHandle(nullptr);
    holderClass.lpfnWndProc = DefWindowProcW;
    holderClass.lpszClassName = cnPanelHolder;
    RegisterClassExW(&holderClass);
  });
  // hidden, and kept off the taskbar and Alt+Tab
  holder = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cnPanelHolder, L"", WS_POPUP, 0, 0, nWidth, nHeight,
                           nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
  if (!holder) return nullptr;
  return CreateWindowExW(0, cnVistaPanel, opts.panel.c_str(), WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0,
                         nWidth, nHeight, holder, nullptr, GetModuleHandle(nullptr), this);
}

LRESULT CALLBACK WebView::PanelProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  const auto self = reinterpret_cast<WebView*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE:
      SetWindowLongPtrW(hWnd, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams));
      return TRUE;
    case WM_READY:
      self->onReady();
      return 0;
    case WM_TASK:
      if (self->view) self->processTasks();
      return 0;
    case WM_SIZE:
      if (self->ctrl) self->onResize();
      return 0;
    case WM_TIMER:
      if (wParam == PANEL_TIMER) {
        KillTimer(hWnd, PANEL_TIMER);
        bool waiting;
        {
          std::lock_guard lock(panelMutex);
          waiting = !self->panelHost;
        }
        if (waiting) {
          logger.info(L"No window took panel " + self->opts.panel + L", closing it");
          PostMessageW(hWnd, WM_CLOSE, 0, 0);
        }
        return 0;
      }
      break;
    case WM_CLOSE:
      DestroyWindow(hWnd);
      if (self->holder) {
        DestroyWindow(self->holder);
        self->holder = nullptr;
      }
      return 0;
    case WM_DESTROY: {
      {
        std::lock_guard lock(panelMutex);
        self->panelHost = nullptr;
      }
      self->closed = true;
      PostQuitMessage(0);
      self->onClose();
      return 0;
    }
  }
  return DefWindowProcW(hWnd, msg, wParam, lParam);
}

WebView* WebView::panelOf(const std::wstring& panelId) {
  for (auto* w : windows()) {
    if (w->isPanel() && !w->closed && w->opts.panel == panelId) return w;
  }
  return nullptr;
}

std::vector<WebView*> WebView::panels() const {
  std::vector<WebView*> out;
  const auto all = windows();
  std::lock_guard lock(panelMutex);
  for (auto* w : all) {
    if (w->isPanel() && !w->closed && w->panelHost == this) out.push_back(w);
  }
  return out;
}

void WebView::applyPanel(HWND parent, RECT rect, bool visible, bool throttled, std::vector<RECT> cut) {
  HWND h = hWnd;
  if (!h || !ctrl) return;
  if (!parent) return parkPanel();
  KillTimer(h, PANEL_TIMER);
  if (GetParent(h) != parent) {
    ShowWindow(h, SW_HIDE);
    SetParent(h, parent);
    // its popups were placed in the window it left, and are owned by it
    hidePopups();
    for (const auto& popup : popups) SetWindowLongPtrW(popup->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(popupOwner()));
  }
  if (cut != panelCut) {
    panelCut = cut;
    HRGN region = nullptr;
    if (!cut.empty()) {
      region = CreateRectRgn(0, 0, rect.right - rect.left, rect.bottom - rect.top);
      for (const RECT& r : cut) {
        HRGN hole = CreateRectRgnIndirect(&r);
        CombineRgn(region, region, hole, RGN_DIFF);
        DeleteObject(hole);
      }
    }
    // the system owns the region once set; null takes it off
    SetWindowRgn(h, region, TRUE);
  }
  const bool shown = visible && rect.right > rect.left && rect.bottom > rect.top;
  SetWindowPos(h, HWND_TOP, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
               SWP_NOACTIVATE | (shown ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
  // a panel behind another tab is throttled; one hidden for a moment - held during a drag - is not,
  // so it shows again at once
  ctrl->put_IsVisible(shown || !throttled);
  ctrl->NotifyParentWindowPositionChanged();
}

void WebView::parkPanel() {
  HWND h = hWnd;
  if (!h) return;
  ShowWindow(h, SW_HIDE);
  // owned by the window it left, which may be closing: the holder keeps them meanwhile
  hidePopups();
  for (const auto& popup : popups) SetWindowLongPtrW(popup->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(holder));
  if (holder && GetParent(h) != holder) SetParent(h, holder);
  SetTimer(h, PANEL_TIMER, PANEL_GRACE_MS, nullptr);
}

void WebView::syncPanel(WebView* panel) const {
  RECT rect{};
  bool wanted;
  {
    std::lock_guard lock(panelMutex);
    if (panel->panelHost != this) return;
    rect = panel->panelRect;
    wanted = panel->panelWanted;
  }
  std::vector<RECT> cut;
  for (const RECT& o : occluders) {
    RECT hit{};
    if (IntersectRect(&hit, &o, &rect)) {
      OffsetRect(&hit, -rect.left, -rect.top);
      cut.push_back(hit);
    }
  }
  HWND parent = hWnd;
  const bool visible = wanted && !holding;
  const bool throttled = !wanted;
  panel->post([panel, parent, rect, visible, throttled, cut = std::move(cut)]() mutable {
    panel->applyPanel(parent, rect, visible, throttled, std::move(cut));
  });
}

void WebView::mountPanel(const std::wstring& panelId, const std::wstring& url) const {
  if (panelId.empty() || isPanel()) return;
  auto* self = const_cast<WebView*>(this);
  if (WebView* panel = panelOf(panelId)) {
    // docked here from another window, or this one reloaded: the same page, as it was; shown once
    // the page says where
    std::lock_guard lock(panelMutex);
    panel->panelHost = self;
    panel->panelWanted = false;
    return;
  }
  if (url.empty()) return;
  RECT client{};
  GetClientRect(hWnd, &client);
  auto created = std::make_unique<WebView>(Options{
      .width = std::max<int>(client.right / 2, 100),
      .height = std::max<int>(client.bottom / 2, 100),
      .webRoot = opts.webRoot,
      .panel = panelId,
  });
  {
    std::lock_guard lock(panelMutex);
    created->panelHost = self;
  }
  logger.info(L"Opening panel " + panelId + L": " + url);
  created->navigateTo(url);
  adopt(std::move(created));
}

void WebView::placePanels(const std::vector<PanelPlace>& places) const {
  const double k = GetDpiForWindow(hWnd) / 96.0;
  for (const auto& place : places) {
    WebView* panel = panelOf(place.id);
    if (!panel) continue;
    {
      std::lock_guard lock(panelMutex);
      if (panel->panelHost != this) continue;
      panel->panelRect = {std::lround(place.x * k), std::lround(place.y * k), std::lround((place.x + place.width) * k),
                          std::lround((place.y + place.height) * k)};
      panel->panelWanted = place.visible;
    }
    syncPanel(panel);
  }
}

void WebView::releasePanel(const std::wstring& panelId) const {
  WebView* panel = panelOf(panelId);
  if (!panel) return;
  {
    std::lock_guard lock(panelMutex);
    // taken by another window already: it is that one's now
    if (panel->panelHost != this) return;
    panel->panelHost = nullptr;
  }
  panel->post([panel] { panel->parkPanel(); });
}

void WebView::destroyPanel(const std::wstring& panelId) const {
  WebView* panel = panelOf(panelId);
  if (!panel) return;
  {
    std::lock_guard lock(panelMutex);
    if (panel->panelHost && panel->panelHost != this) return;
    panel->panelHost = nullptr;
  }
  if (HWND h = panel->hWnd) PostMessageW(h, WM_CLOSE, 0, 0);
}

void WebView::releasePanels(bool now) const {
  for (WebView* panel : panels()) {
    {
      std::lock_guard lock(panelMutex);
      if (panel->panelHost != this) continue;
      panel->panelHost = nullptr;
    }
    // this window is going: its children would go with it, so they move out before it does
    if (HWND h = panel->hWnd; now && h && panel->holder) {
      ShowWindow(h, SW_HIDE);
      SetParent(h, panel->holder);
    }
    panel->post([panel] { panel->parkPanel(); });
  }
}

void WebView::occludePanels(const std::vector<RECT>& rects) const {
  if (rects == occluders) return;
  occluders = rects;
  for (WebView* panel : panels()) syncPanel(panel);
}

void WebView::holdPanels(bool hold) const {
  if (hold == holding) return;
  holding = hold;
  auto* self = const_cast<WebView*>(this);
  for (WebView* panel : panels()) {
    if (hold) {
      // the picture first, then hidden: the page shows the picture in the panel's place meanwhile
      panel->post([panel, self] { panel->snapshotPanel(self); });
    } else {
      syncPanel(panel);
      postJson(L"{\"type\":\"panelSnapshot\",\"payload\":{\"id\":" + jsonString(panel->opts.panel) +
               L",\"png\":\"\"}}");
    }
  }
}

void WebView::snapshotPanel(WebView* host) const {
  auto* self = const_cast<WebView*>(this);
  const auto hide = [self, host] {
    // hidden until the drag is over, if it is still held, and still its
    host->post([host, self] { host->syncPanel(self); });
  };
  if (!view || !IsWindowVisible(hWnd)) return hide();
  wil::com_ptr<IStream> stream;
  if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return hide();
  view->CapturePreview(
      COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.get(),
      Callback<ICoreWebView2CapturePreviewCompletedHandler>([self, host, stream, hide](HRESULT hr) -> HRESULT {
        std::wstring png;
        HGLOBAL global = nullptr;
        if (SUCCEEDED(hr) && SUCCEEDED(GetHGlobalFromStream(stream.get(), &global))) {
          const auto size = static_cast<DWORD>(GlobalSize(global));
          if (const auto* bytes = static_cast<const BYTE*>(GlobalLock(global))) {
            DWORD length = 0;
            CryptBinaryToStringW(bytes, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &length);
            png.resize(length);
            if (length &&
                CryptBinaryToStringW(bytes, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, png.data(), &length)) {
              png.resize(length);
            } else {
              png.clear();
            }
            GlobalUnlock(global);
          }
        }
        if (!png.empty()) {
          host->postJson(L"{\"type\":\"panelSnapshot\",\"payload\":{\"id\":" + jsonString(self->opts.panel) +
                         L",\"png\":\"" + png + L"\"}}");
        }
        hide();
        return S_OK;
      }).Get());
}

// The vista window - not a panel - whose root is `root`
static WebView* windowOf(HWND root) {
  if (!root) return nullptr;
  for (auto* w : WebView::windows()) {
    if (!w->isPanelWindow() && w->hostHwnd() == root) return w;
  }
  return nullptr;
}

void WebView::trackTabDrag(HWND under, bool done) const {
  WebView* over = done ? nullptr : windowOf(under);
  if (over == tabOver) return;
  if (WebView* was = tabOver) was->post([was] { was->holdPanels(false); });
  tabOver = over;
  if (over) over->post([over] { over->holdPanels(true); });
}

void WebView::trackWindowDrag(bool drop) const {
  if (!dockable) return;
  POINT cursor{};
  GetCursorPos(&cursor);
  // the first window below this one in z-order that has the cursor; another application's covering
  // it there hides it
  WebView* target = nullptr;
  for (HWND w = GetWindow(hWnd, GW_HWNDNEXT); w && !drop; w = GetWindow(w, GW_HWNDNEXT)) {
    if (!IsWindowVisible(w) || IsIconic(w)) continue;
    const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if ((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) continue;
    BOOL cloaked = FALSE;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    RECT r{};
    if (cloaked || !GetWindowRect(w, &r) || !PtInRect(&r, cursor)) continue;
    // a popup - a float's window - stands for the window it is owned by
    target = windowOf(ownerOfPopup(w));
    break;
  }
  const auto at = [&cursor](WebView* w) {
    POINT p = cursor;
    ScreenToClient(w->hostHwnd(), &p);
    const double k = GetDpiForWindow(w->hostHwnd()) / 96.0;
    return std::format(L"\"x\":{},\"y\":{}", p.x / k, p.y / k);
  };
  WebView* was = dragOver;
  if (drop) {
    dragOver = nullptr;
    if (was) {
      was->postJson(std::format(L"{{\"type\":\"windowDrop\",\"payload\":{{\"source\":{},{}}}}}", id, at(was)));
      was->post([was] { was->holdPanels(false); });
    }
    return;
  }
  if (was && was != target) {
    was->postJson(L"{\"type\":\"windowDrag\",\"payload\":null}");
    was->post([was] { was->holdPanels(false); });
  }
  dragOver = target;
  if (!target) return;
  if (was != target) target->post([target] { target->holdPanels(true); });
  target->postJson(std::format(L"{{\"type\":\"windowDrag\",\"payload\":{{\"source\":{},{}}}}}", id, at(target)));
}

WebView* WebView::panelHostNow() const {
  std::lock_guard lock(panelMutex);
  return panelHost;
}
