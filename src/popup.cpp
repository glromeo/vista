// Popup windows: menus, dropdowns and other popups drawn past the window, in the page's own DOM.
//
// The page opens one with window.open("about:blank", "vista-popup:<name>", "popup"). Such a request is
// given a window of its own here: frameless, transparent, never activated, owned by the page's window,
// holding a WebView created in the page's environment and handed to the request (put_NewWindow). So the
// popup's document is the opener's, as a window.open'd about:blank is: same origin, same process, and
// scriptable from the opener at once. The page moves live DOM - its popup's content, with its listeners
// and state - into that document, and says where it goes with chrome.vista.popups.place(); it stays
// hidden until then. No user activation is asked for, nothing leaks per show, and the keyboard stays with
// the opener, which drives a menu or a list from its trigger: the popup's windows take neither the
// activation nor the focus - until the page gives a popup the keyboard, for a text field in it, with
// chrome.vista.popups.focus(). The WebView is visually hosted, drawn into a DirectComposition visual of the
// popup window, and its mouse input sent by the input window over it: presses by DevTools, which the
// browser doesn't answer by focusing the WebView, as it would a windowed one clicked.
//
// Its WebView keeps the opener's scale, whichever monitor it is on, so CSS px are the same in both
// documents. Every other window.open is left to WebView2 as before.
#include "webview.h"
#include "logger.h"
#include <algorithm>
#include <cmath>
#include <mutex>
#include <windowsx.h>
#include <wrl.h>

using namespace Microsoft::WRL;

static constexpr LPCWSTR cnVistaPopup = L"VistaPopup";
static constexpr std::wstring_view POPUP_PREFIX = L"vista-popup:";

// The mouse, for the WebView: in client px, which are the WebView's
LRESULT CALLBACK WebView::PopupProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  // a click on it neither activates it nor takes the activation from the opener's window
  if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  auto* popup = reinterpret_cast<Popup*>(GetWindowLongPtrW(hWnd, GWLP_USERDATA));
  if (!popup || !popup->comp) return DefWindowProcW(hWnd, msg, wParam, lParam);
  std::optional<COREWEBVIEW2_MOUSE_EVENT_KIND> kind;
  UINT32 data = 0;
  // the mouse comes to the input window, over the content; the WebView fills the popup window
  POINT at{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
  MapWindowPoints(hWnd, popup->hwnd, &at, 1);
  switch (msg) {
    case WM_SETCURSOR:
      if (LOWORD(lParam) == HTCLIENT) {
        HCURSOR cursor = nullptr;
        if (SUCCEEDED(popup->comp->get_Cursor(&cursor)) && cursor) {
          SetCursor(cursor);
          return TRUE;
        }
      }
      break;
    case WM_MOUSEMOVE:
      kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
      if (!popup->tracking) {
        TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, hWnd, 0};
        popup->tracking = TrackMouseEvent(&track);
      }
      break;
    case WM_MOUSELEAVE:
      popup->tracking = false;
      popup->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{});
      return 0;
    case WM_LBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN; break;
    case WM_LBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP; break;
    case WM_LBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOUBLE_CLICK; break;
    case WM_RBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN; break;
    case WM_RBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP; break;
    case WM_RBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOUBLE_CLICK; break;
    case WM_MBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN; break;
    case WM_MBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP; break;
    case WM_MBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOUBLE_CLICK; break;
    case WM_XBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOWN; data = GET_XBUTTON_WPARAM(wParam); break;
    case WM_XBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_UP; data = GET_XBUTTON_WPARAM(wParam); break;
    case WM_XBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOUBLE_CLICK; data = GET_XBUTTON_WPARAM(wParam); break;
    // over the popup though another window has the focus - Windows sends the wheel to the window under
    // the cursor - in screen px
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
      kind = msg == WM_MOUSEWHEEL ? COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL : COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL;
      data = static_cast<UINT32>(static_cast<INT32>(GET_WHEEL_DELTA_WPARAM(wParam)));
      at = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ScreenToClient(popup->hwnd, &at);
      break;
  }
  if (!kind) return DefWindowProcW(hWnd, msg, wParam, lParam);
  // a press keeps the mouse until every button is up: a drag - a scrollbar's thumb - may leave the popup
  const bool down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN;
  const bool twice = msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK || msg == WM_XBUTTONDBLCLK;
  const bool up = msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_XBUTTONUP;
  const WORD state = GET_KEYSTATE_WPARAM(wParam);
  if (down || twice) SetCapture(hWnd);
  if (down || twice || up) {
    // The buttons go to the page by DevTools rather than SendMouseInput: pressed, the WebView would take
    // the focus - inside the browser, whatever Win32 says - and the opener's page would lose it: blurred,
    // a dropdown closes before the click picks anything. Dispatched to the page, the press is the page's
    // alone, as the page sees it: the same mousedown, mouseup, click and dblclick.
    if (down) popup->clicks = 1;
    if (twice) popup->clicks = 2;
    double scale = 1, zoom = 1;
    if (auto c3 = popup->ctrl.try_query<ICoreWebView2Controller3>()) c3->get_RasterizationScale(&scale);
    popup->ctrl->get_ZoomFactor(&zoom);
    const wchar_t* button = L"left";
    if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK) button = L"right";
    if (msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MBUTTONDBLCLK) button = L"middle";
    if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP || msg == WM_XBUTTONDBLCLK) button = data == XBUTTON1 ? L"back" : L"forward";
    const int buttons = (state & MK_LBUTTON ? 1 : 0) | (state & MK_RBUTTON ? 2 : 0) | (state & MK_MBUTTON ? 4 : 0) |
                        (state & MK_XBUTTON1 ? 8 : 0) | (state & MK_XBUTTON2 ? 16 : 0);
    const int modifiers = (GetKeyState(VK_MENU) < 0 ? 1 : 0) | (state & MK_CONTROL ? 2 : 0) |
                          (GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0 ? 4 : 0) | (state & MK_SHIFT ? 8 : 0);
    const std::wstring params = std::wstring(L"{\"type\":\"") + (up ? L"mouseReleased" : L"mousePressed") +
                                L"\",\"x\":" + std::to_wstring(at.x / (scale * zoom)) + L",\"y\":" +
                                std::to_wstring(at.y / (scale * zoom)) + L",\"button\":\"" + button +
                                L"\",\"buttons\":" + std::to_wstring(buttons) + L",\"clickCount\":" +
                                std::to_wstring(popup->clicks) + L",\"modifiers\":" + std::to_wstring(modifiers) + L"}";
    popup->view->CallDevToolsProtocolMethod(
        L"Input.dispatchMouseEvent", params.c_str(),
        Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([](HRESULT, LPCWSTR) { return S_OK; }).Get());
  } else {
    popup->comp->SendMouseInput(*kind, static_cast<COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS>(state), data, at);
  }
  if (up && !(state & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) ReleaseCapture();
  return 0;
}

static void registerPopupClass(WNDPROC proc) {
  static std::once_flag once;
  std::call_once(once, [proc] {
    WNDCLASSEXW wc = {sizeof(WNDCLASSEXW)};
    wc.hInstance = GetModuleHandle(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = proc;
    wc.style = CS_DBLCLKS;
    wc.lpszClassName = cnVistaPopup;
    RegisterClassExW(&wc);
  });
}

// The focus goes to a popup window only when its page asks for the keyboard - a text field clicked in
// it - and only to that one: keyboardPopup. Else, clicked, a visually hosted WebView sets the focus on
// the window it is drawn into, which would take it from the opener's view - its page blurred, a dropdown
// closed before the click picks anything. That SetFocus is on this thread, so a CBT hook on it can refuse
// it: the opener keeps the focus, and the WebView still gets the click.
static thread_local HWND keyboardPopup = nullptr;
static thread_local HHOOK focusHook = nullptr;

static LRESULT CALLBACK refuseFocus(int code, WPARAM wParam, LPARAM lParam) {
  if (code == HCBT_SETFOCUS && wParam) {
    wchar_t name[32]{};
    HWND gaining = GetAncestor(reinterpret_cast<HWND>(wParam), GA_ROOT);
    if (gaining != keyboardPopup && GetClassNameW(gaining, name, 32) && std::wstring_view(name) == cnVistaPopup) return 1;
  }
  return CallNextHookEx(nullptr, code, wParam, lParam);
}

HWND WebView::ownerOfPopup(HWND window) {
  wchar_t name[32]{};
  while (window && GetClassNameW(window, name, 32) && std::wstring_view(name) == cnVistaPopup) {
    window = GetWindow(window, GW_OWNER);
  }
  return window;
}

// The drags over a popup's content - a dock tab dragged onto a float - for its WebView. Visually hosted,
// the WebView has no window to be OLE's drop target: the input window over the content is, and hands
// each call on (ICoreWebView2CompositionController3), the point in the WebView's client px - it fills
// the popup window. A drop leaves the drag to the page, which moves the tab as it does in any window
class PopupDropTarget : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDropTarget> {
  HWND window;
  wil::com_ptr<ICoreWebView2CompositionController3> comp;

  POINT at(POINTL cursor) const {
    POINT p{cursor.x, cursor.y};
    ScreenToClient(window, &p);
    return p;
  }

public:
  PopupDropTarget(HWND window, wil::com_ptr<ICoreWebView2CompositionController3> comp) : window(window), comp(std::move(comp)) {}
  STDMETHODIMP DragEnter(IDataObject* data, DWORD keys, POINTL cursor, DWORD* effect) override {
    return comp->DragEnter(data, keys, at(cursor), effect);
  }
  STDMETHODIMP DragOver(DWORD keys, POINTL cursor, DWORD* effect) override {
    return comp->DragOver(keys, at(cursor), effect);
  }
  STDMETHODIMP DragLeave() override { return comp->DragLeave(); }
  STDMETHODIMP Drop(IDataObject* data, DWORD keys, POINTL cursor, DWORD* effect) override {
    return comp->Drop(data, keys, at(cursor), effect);
  }
};

// The window a popup is owned by: the page's own, or - for a panel - the window showing it now
HWND WebView::popupOwner() const {
  HWND root = GetAncestor(hWnd, GA_ROOT);
  return isPanel() && root == holder ? holder : root;
}

double WebView::cssScale() const {
  double zoom = 1;
  if (!ctrl || FAILED(ctrl->get_ZoomFactor(&zoom))) zoom = 1;
  return GetDpiForWindow(hWnd) / 96.0 * zoom;
}

void WebView::setupPopups() const {
  EventRegistrationToken token;
  view->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [this](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
            wil::com_ptr<ICoreWebView2NewWindowRequestedEventArgs> request = args;
            auto named = request.try_query<ICoreWebView2NewWindowRequestedEventArgs2>();
            wil::unique_cotaskmem_string name, uri;
            if (!named || FAILED(named->get_Name(&name)) || !name) return S_OK;
            request->get_Uri(&uri);
            const std::wstring_view n = name.get();
            if (!n.starts_with(POPUP_PREFIX) || !uri || std::wstring_view(uri.get()) != L"about:blank") return S_OK;
            openPopup(std::wstring(n.substr(POPUP_PREFIX.size())), request);
            return S_OK;
          }).Get(),
      &token);
}

void WebView::openPopup(std::wstring name, wil::com_ptr<ICoreWebView2NewWindowRequestedEventArgs> request) const {
  registerPopupClass(&WebView::PopupProc);
  if (!focusHook) focusHook = SetWindowsHookExW(WH_CBT, refuseFocus, nullptr, GetCurrentThreadId());
  // one per name: a page reloaded opens its popups again
  destroyPopup(name);
  wil::com_ptr<ICoreWebView2Deferral> deferral;
  request->GetDeferral(&deferral);
  // Two windows. The popup window draws: its content and the bleed around it - a shadow, an arrow -
  // and the mouse goes through all of it, layered and transparent. Over the content, an input window
  // of its own - drawing nothing - takes the mouse for the WebView: a window's hit-test can't hand the
  // mouse on to the opener's page, in the browser's process.
  HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED |
                                    WS_EX_TRANSPARENT,
                                cnVistaPopup, L"", WS_POPUP, 0, 0, 1, 1, popupOwner(), nullptr, GetModuleHandle(nullptr), nullptr);
  HWND input = window ? CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, cnVistaPopup,
                                        L"", WS_POPUP, 0, 0, 1, 1, window, nullptr, GetModuleHandle(nullptr), nullptr)
                      : nullptr;
  if (!input || !env) {
    if (window) DestroyWindow(window);
    deferral->Complete();
    return;
  }
  // a layered window shows nothing until told how opaque it is: all of it, as its visual says
  SetLayeredWindowAttributes(window, 0, 255, LWA_ALPHA);
  auto env3 = env.try_query<ICoreWebView2Environment3>();
  auto popup = std::make_unique<Popup>();
  popup->name = name;
  popup->hwnd = window;
  popup->input = input;
  // what it draws: a visual of the window's, topmost, so per-pixel transparent over whatever is under it
  if (!env3 || FAILED(DCompositionCreateDevice2(nullptr, IID_PPV_ARGS(&popup->dcomp))) ||
      FAILED(popup->dcomp->CreateTargetForHwnd(window, TRUE, &popup->target)) ||
      FAILED(popup->dcomp->CreateVisual(&popup->visual)) || FAILED(popup->target->SetRoot(popup->visual.get()))) {
    logger.error("Popup: no DirectComposition");
    DestroyWindow(window);
    deferral->Complete();
    return;
  }
  Popup* raw = popup.get();
  SetWindowLongPtrW(input, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(raw));
  popups.push_back(std::move(popup));
  env3->CreateCoreWebView2CompositionController(
      window, Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                  [this, raw, request, deferral](HRESULT result, ICoreWebView2CompositionController* composition) -> HRESULT {
                    const auto alive = std::ranges::any_of(popups, [raw](const auto& p) { return p.get() == raw; });
                    if (!composition || !alive) {
                      logger.error("Popup controller creation failed: {:#x}", static_cast<unsigned>(result));
                      deferral->Complete();
                      return S_OK;
                    }
                    raw->comp = composition;
                    raw->ctrl = raw->comp.query<ICoreWebView2Controller>();
                    // OLE's drops on the input window, for the WebView; OleInitialize is counted, and
                    // the drag image's window needs it on this thread too
                    if (auto comp3 = raw->comp.try_query<ICoreWebView2CompositionController3>()) {
                      OleInitialize(nullptr);
                      auto target = Make<PopupDropTarget>(raw->hwnd, comp3);
                      if (SUCCEEDED(RegisterDragDrop(raw->input, target.Get()))) raw->drop = target.Get();
                    }
                    raw->ctrl->get_CoreWebView2(&raw->view);
                    raw->comp->put_RootVisualTarget(raw->visual.get());
                    raw->dcomp->Commit();
                    if (auto c2 = raw->ctrl.try_query<ICoreWebView2Controller2>()) c2->put_DefaultBackgroundColor({0, 0, 0, 0});
                    // the opener's scale, not its monitor's: CSS px the same in both documents
                    if (auto c3 = raw->ctrl.try_query<ICoreWebView2Controller3>()) {
                      c3->put_ShouldDetectMonitorScaleChanges(FALSE);
                      c3->put_RasterizationScale(GetDpiForWindow(hWnd) / 96.0);
                    }
                    double zoom = 1;
                    if (ctrl && SUCCEEDED(ctrl->get_ZoomFactor(&zoom))) raw->ctrl->put_ZoomFactor(zoom);
                    wil::com_ptr<ICoreWebView2Settings> settings;
                    raw->view->get_Settings(&settings);
                    settings->put_AreDefaultContextMenusEnabled(FALSE);
                    settings->put_IsStatusBarEnabled(FALSE);
                    settings->put_IsZoomControlEnabled(FALSE);
                    if (auto s3 = settings.try_query<ICoreWebView2Settings3>()) s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
                    EventRegistrationToken token;
                    // the page's popup.close(), as it goes - pagehide - or lets the popup go
                    raw->view->add_WindowCloseRequested(
                        Callback<ICoreWebView2WindowCloseRequestedEventHandler>([this, raw](ICoreWebView2*, IUnknown*) -> HRESULT {
                          const std::wstring name = raw->name;
                          const_cast<WebView*>(this)->post([this, name] { destroyPopup(name); });
                          return S_OK;
                        }).Get(),
                        &token);
                    // not given the focus, it shouldn't take it; if it ever does, it goes straight back to
                    // the opener's page - a menu's keyboard, an input's caret
                    raw->ctrl->add_GotFocus(
                        Callback<ICoreWebView2FocusChangedEventHandler>([this, raw](ICoreWebView2Controller*, IUnknown*) -> HRESULT {
                          if (keyboardPopup == raw->hwnd) return S_OK;
                          logger.debug("Popup took the focus: back to the opener");
                          if (ctrl) ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                          return S_OK;
                        }).Get(),
                        &token);
                    // Tab past its last field, or Shift+Tab before its first: the keyboard goes back to
                    // the opener's page, where the popup's trigger has the focus still
                    raw->ctrl->add_MoveFocusRequested(
                        Callback<ICoreWebView2MoveFocusRequestedEventHandler>(
                            [this, raw](ICoreWebView2Controller*, ICoreWebView2MoveFocusRequestedEventArgs* args) -> HRESULT {
                              args->put_Handled(TRUE);
                              if (keyboardPopup == raw->hwnd) giveKeyboardBack();
                              return S_OK;
                            })
                            .Get(),
                        &token);
                    request->put_NewWindow(raw->view.get());
                    request->put_Handled(TRUE);
                    deferral->Complete();
                    logger.info(L"Popup opened: " + raw->name);
                    return S_OK;
                  }).Get());
}

WebView::Popup* WebView::popupNamed(const std::wstring& name) const {
  const auto it = std::ranges::find_if(popups, [&](const auto& p) { return p->name == name; });
  return it == popups.end() ? nullptr : it->get();
}

void WebView::placePopup(const std::wstring& name, std::optional<std::array<double, 5>> rect, bool raise) const {
  Popup* popup = popupNamed(name);
  if (!popup || !popup->ctrl) return;
  if (!rect) {
    // hidden with the keyboard, it gives it back first: else Windows activates whatever window it likes
    if (keyboardPopup == popup->hwnd) giveKeyboardBack();
    ShowWindow(popup->input, SW_HIDE);
    ShowWindow(popup->hwnd, SW_HIDE);
    popup->shown = false;
    return;
  }
  const auto [x, y, width, height, bleed] = *rect;
  const double k = cssScale();
  POINT origin{};  // the view fills its window's client area
  ClientToScreen(hWnd, &origin);
  const auto px = [k](double css) { return static_cast<int>(std::lround(css * k)); };
  const int left = origin.x + px(x - bleed), top = origin.y + px(y - bleed);
  const int w = std::max(1, static_cast<int>(std::ceil((width + 2 * bleed) * k)));
  const int h = std::max(1, static_cast<int>(std::ceil((height + 2 * bleed) * k)));
  const int inX = px(x) - px(x - bleed), inY = px(y) - px(y - bleed);
  const int inW = std::max(1, static_cast<int>(std::ceil(width * k))), inH = std::max(1, static_cast<int>(std::ceil(height * k)));
  // a panel's popup goes with the window showing it now
  if (HWND owner = popupOwner(); reinterpret_cast<HWND>(GetWindowLongPtrW(popup->hwnd, GWLP_HWNDPARENT)) != owner) {
    SetWindowLongPtrW(popup->hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
  }
  if (auto c3 = popup->ctrl.try_query<ICoreWebView2Controller3>()) c3->put_RasterizationScale(GetDpiForWindow(hWnd) / 96.0);
  // on top of the popups shown before - a submenu over its menu - as it shows; moved after that, it
  // keeps its place among them, unless raised - a float pressed, over the other floats
  SetWindowPos(popup->hwnd, HWND_TOP, left, top, w, h,
               SWP_NOACTIVATE | SWP_SHOWWINDOW | (popup->shown && !raise ? SWP_NOZORDER : 0));
  popup->ctrl->put_Bounds(RECT{0, 0, w, h});
  // created in a hidden window, its WebView starts out hidden: it would show nothing
  popup->ctrl->put_IsVisible(TRUE);
  popup->ctrl->NotifyParentWindowPositionChanged();
  // owned by the popup window, over it
  SetWindowPos(popup->input, HWND_TOP, left + inX, top + inY, inW, inH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  popup->shown = true;
}

void WebView::focusPopup(const std::optional<std::wstring>& name) const {
  Popup* popup = name ? popupNamed(*name) : nullptr;
  if (!popup || !popup->shown || !popup->ctrl) {
    if (keyboardPopup && std::ranges::any_of(popups, [](const auto& p) { return p->hwnd == keyboardPopup; })) giveKeyboardBack();
    return;
  }
  if (keyboardPopup == popup->hwnd) return;
  // the hook lets its window have the focus, which activates it: keys go to its page. The opener's window
  // isn't active meanwhile - its page blurred - and is again once the keyboard is back
  keyboardPopup = popup->hwnd;
  logger.debug(L"Popup takes the keyboard: " + popup->name);
  popup->ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

void WebView::giveKeyboardBack() const {
  const HWND had = std::exchange(keyboardPopup, nullptr);
  // only if it has it still: gone to another application, it stays there
  if (GetForegroundWindow() != had || !ctrl) return;
  logger.debug("Popup gives the keyboard back");
  ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

void WebView::hidePopups() const {
  if (keyboardPopup && std::ranges::any_of(popups, [](const auto& p) { return p->hwnd == keyboardPopup; })) giveKeyboardBack();
  for (const auto& popup : popups) {
    ShowWindow(popup->input, SW_HIDE);
    ShowWindow(popup->hwnd, SW_HIDE);
    popup->shown = false;
  }
}

void WebView::destroyPopup(const std::wstring& name) const {
  const auto it = std::ranges::find_if(popups, [&](const auto& p) { return p->name == name; });
  if (it == popups.end()) return;
  std::unique_ptr<Popup> popup = std::move(*it);
  popups.erase(it);
  if (keyboardPopup == popup->hwnd) giveKeyboardBack();
  if (IsWindow(popup->input)) SetWindowLongPtrW(popup->input, GWLP_USERDATA, 0);
  if (popup->drop && IsWindow(popup->input)) RevokeDragDrop(popup->input);
  if (popup->ctrl) popup->ctrl->Close();
  if (IsWindow(popup->hwnd)) DestroyWindow(popup->hwnd);
  logger.info(L"Popup closed: " + name);
}

void WebView::destroyPopups() const {
  while (!popups.empty()) destroyPopup(popups.back()->name);
  if (focusHook) {
    UnhookWindowsHookEx(focusHook);
    focusHook = nullptr;
  }
}
