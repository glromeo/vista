# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

Vista is a lightweight, thread-safe WebView2 wrapper for Windows applications. It embeds Microsoft Edge WebView2 into a frameless native window whose chrome (title bar, drag, min/max/close, snap) is drawn in HTML and driven through a small JS↔native bridge. C++20, COM, Win32.

## Build System

- **CMake 4.0+**, **C++20**, **Windows x64**, MSVC toolchain
- `cmake-build-debug/` is a CLion build dir using **NMake** — it only builds from a VS developer shell (or CLion). From a plain shell use the Visual Studio generator instead.

### Build Commands

```bash
# Visual Studio generator (works from any shell)
cmake -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Debug

# Run the test executables
./build/bin/Debug/test_main.exe
./build/bin/Debug/stories.exe   # needs `npm start` in wizkit/packages/components
```

### Build Output

- **Static library**: `<build>/lib/[<config>/]vista.lib`
- **Test executable**: `<build>/bin/<config>/test_main.exe`
- **vistactl**: `<build>/bin/<config>/vistactl.exe` — the REPL's client (see REPL below)
- **Generated header**: `<build>/generated/interop_js.h` — `src/interop.js` embedded as `Vista::INTEROP_SCRIPT` by `generate/interop_js.cmake`

## Architecture

### Threading Model

Each `WebView` instance runs on **its own dedicated UI thread**:
- Created in the constructor via `std::thread`; COM initialized as `COINIT_APARTMENTTHREADED`
- All WebView2 operations (`env`, `ctrl`, `view`) **must** run on this thread
- Other threads communicate only via the task queue and `PostMessageW`
- `hWnd` is `std::atomic<HWND>` (set on the UI thread once the window exists, read from any thread); `closed` is an `std::atomic<bool>` set on `WM_DESTROY` or if init fails
- Process DPI awareness is set once to Per-Monitor V2

### Task Queue System

- `postTask(lambda)` pushes an `FNTask<FN>` onto `taskQueue` (mutex-protected) and posts `WM_TASK` if the window exists
- `WM_TASK` is ignored until `view` is ready; `onReady()` re-signals to flush tasks queued before that
- `processTasks()` swaps the queue out under the lock, then runs tasks

### Window

A single frameless window style (`src/window.cpp`):
- `WS_OVERLAPPED | WS_MAXIMIZEBOX | WS_THICKFRAME`, no caption; `DwmExtendFrameIntoClientArea` with `-1` margins
- `WM_NCCALCSIZE` insets the client area by the DPI-aware border size to keep native resize borders (only ~2px at the top — known, accepted limitation, see note in `window.cpp`)
- Dragging, min/max/restore, snap and close are requested from JS (see Interop)
- `WM_MOVE` calls `ctrl->NotifyParentWindowPositionChanged()`: without it the page's `screenX`/`screenY` never change after creation, and wizkit's popup layer relies on them to move its popup windows with the window

There is no `floating` option anymore; the old main/floating split was removed.

### Local File Serving (`src/resources.cpp`)

- Virtual host mapping `https://web.local/` → `opts.webRoot` via `ICoreWebView2_3::SetVirtualHostNameToFolderMapping`
- A resource handler with path-traversal protection and MIME detection also exists (`setupResourceHandler`, `vista://` prefix) but is not currently wired up in `onReady()`
- `webRoot` is made absolute in the constructor, relative to the **current working directory**
- `navigateTo()` appends `index.html` to URLs ending in `/`

### Interop (`src/interop.cpp`, `src/interop.js`)

- `interop.js` is injected via `AddScriptToExecuteOnDocumentCreated` as an IIFE receiving `Options` as JSON, and defines `window.chrome.vista` - in the top frame only: WebView2 runs it in iframes too, where messages go to the frame's own `WebMessageReceived` and the `metrics` host object doesn't exist (reading it rejected, uncaught), so a `chrome.vista` there was dead. Same-origin iframes can use `window.top.chrome.vista`:
  - `webRoot`
  - `state` — the JSON `open()` handed this window (`Options::state`, injected raw), `null` for one the native app opened
  - `dragStart(e)` / `drag(e)` / `dragEnd(e)` — window move using screen coords (scaled by DPI natively)
  - `minimize()` / `maximize()` / `restore()`
  - `snap()` — simulates Win+Z to open Snap Layouts. That flyout (explorer's `XamlExplorerHostIslandWindow`) takes the foreground and, unlike a native maximize button's, stays up; `unsnap(buttonRect)` (CSS px of the viewport, called on the button's mouseleave) polls every 100 ms (`SNAP_TIMER`) and presses Esc once the real cursor is off both the flyout and the button. `snap()` while the flyout is up does nothing (Win+Z again wouldn't leave it be)
  - `close()` — closes **without** asking the page (what an `onClose` handler calls); `requestClose()` — closes as the system X / Alt+F4 would, asking first (what a close *button* calls); `quit()` — closes every window, unasked (`WebView::quitAll()`, also catching windows still being created)
  - `onClose(handler)` — from then on `WM_CLOSE` posts `{type:"closing"}` to the page instead of destroying, and arms a 3 s `CLOSE_TIMER` that destroys anyway (hung page). Reset on navigation (`NavigationStarting`), so a reloaded page must register again. Pages that never call it close as before
  - `placement` / `onPlacement(cb)` / `setPlacement(p)` — `Placement {x, y, width, height, maximized}` is the **normal** rect from `GetWindowPlacement` (physical px, workspace coords). Reported on `WM_EXITSIZEMOVE`, on `dragEnd`, on `WM_SIZE` when maximized changes, after `setPlacement`, and once on load (interop.js asks). Applied with `SetWindowPlacement` only if `MonitorFromRect` finds a monitor
  - `open({url?, state?, width?, height?, placement?})` — another window at the **cursor** (`GetCursorPos`, not the page's coords; kept within the work area of the cursor's monitor), or at `placement` (`Options::placement`); same `webRoot`; sizes in CSS px scaled by DPI, default this window's size; url defaults to this page's. Owned by the registry (see Lifecycle)
  - `getProcessInfos()` → `Promise<{pids:{browser,renderer,gpu,utility[]}}>`
  - `showDragImage(away)` / `takeDragImage(rect, atX, atY, radius)` (→ `Promise`, resolved by a `dragImageTaken` message once the screen is taken) / `hideDragImage()` — a dragged dock tab past its window. wizkit's `DockLayout` drags a tab as IntelliJ does: an accent chip of the tab (icon, title) under the pointer, drawn by the page; the HTML5 drag image is blank (Chromium draws one translucent, Windows fades large ones' edges). The chip can't be drawn past the page, so the layout (its `dragImage` prop, which `WindowDock` passes) calls `show(away)` at drag start: vista tracks the cursor and posts `{type:"dragImageAway", payload:{away}}` as its picture takes over and back — the cursor off the window (`WindowFromPoint` → `GA_ROOT` ≠ `hWnd`; a page's `dragleave` can't tell for sure), or the picture at the cursor not wholly in the client rect, where the window would clip the page's chip — and the page hides its chip while away. As the drag starts, the layout puts a chip over the tab, on whole device pixels, and `take` captures the screen in `rect` (CSS px of the viewport, clipped to the window; read unrounded — `realOf`, not `numberOf`, whose whole CSS px land between device pixels at 150%), `atX`/`atY` the pointer on it, its corners cut to `radius` (`SetWindowRgn`); the chip stays until it resolves. The picture goes in a `VistaDragImage` window (created by `show`, filled by `take`) — `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE`, owned, `UpdateLayeredWindow` with constant alpha 255 so it is solid; layered + transparent keeps it out of hit-testing, so OLE still drops on what is under it — except over a window of no vista window of this process (the desktop, another app), which refuses the drop (the no-drop cursor, though the tab tears off there): then it drops `WS_EX_TRANSPARENT` and, an OLE drop target (`DragImageTarget`, `RegisterDragDrop`, `OleInitialize` on the UI thread), takes it as a move, so the page tears off after `CLAIM_MS`. Finding what is under it then skips it (`rootUnder`: z-order below it) — shown only while away (otherwise the page draws the chip), following it through a `WH_MOUSE_LL` hook (real input) and a 10 ms `DRAG_IMAGE_TIMER` polling `GetCursorPos` (which also sees `SetCursorPos`) that removes it once the primary button is up; `hide` (`dragend`) removes it
- Commands travel as JSON web messages (`{type, payload}`) parsed with rapidjson in `onJsonWebMessage`; string messages are just logged. Native → page messages (`placement`, `closing`) go through `PostWebMessageAsJson` and arrive as `chrome.webview` `message` events, dispatched in interop.js
- ⚠️ rapidjson **asserts (aborting the process) on a getter of the wrong type** — check `IsXxx()` before every `GetXxx()`. Numbers go through `numberOf()` / `placementOf()`: pointer-event coordinates are fractional at display scaling above 100%, so `GetInt()` on them crashed the app
- All windows share the default user-data folder → one browser process and one origin (`https://web.local`), so `BroadcastChannel`, `localStorage` and HTML5 drag-and-drop (custom MIME types included) work between windows. wizkit's `DockLayout`/`@wizkit/vista` rely on this to move tabs between windows
- `getProcessInfos` is a COM `IDispatch` host object (`MetricsHostObject`, exposed as `chrome.webview.hostObjects.metrics`) using `ICoreWebView2Environment14::GetProcessExtendedInfos`; the renderer PID is the one hosting this view's main frame (`ICoreWebView2_20::get_FrameId`)
- To add a command: add a method in `interop.js` that posts `{type: ...}`, then handle that `type` in `onJsonWebMessage`

### Popup windows (`src/popup.cpp`, `docs/popup-windows.md`)

Popups (menus, dropdowns, popovers, submenus, tooltips) are drawn past the window's bounds in popup windows the page opens itself: `window.open("about:blank", "vista-popup:<name>", "popup")` from the top window. `NewWindowRequested` hands the request a WebView of vista's own, so the popup is the page's: same origin, same renderer, its DOM reached synchronously; wizkit moves the popup's live content into it. In short:
- Two windows per popup, owned by the opener's root window: one draws (frameless, `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP`, the WebView visually hosted in a DirectComposition visual, transparent background) and lets the mouse through; one over the content only (`input`) takes the mouse and sends it to the WebView. The drawing window is larger than the content by the page's `bleed`, room for shadows and arrows. A hit-test (`HTTRANSPARENT`) can't do this: it hands the mouse on only to windows of the same thread, and the opener's page is in the browser's process
- Neither takes the activation (`WS_EX_NOACTIVATE`, `MA_NOACTIVATE`) nor, unasked, the focus: the keyboard stays in the opener's page, which drives menus and lists from their trigger. Button presses go to the popup's page by DevTools `Input.dispatchMouseEvent`: through `SendMouseInput` the browser focuses the popup's WebView on a press, whatever Win32 says, and the opener's page blurs (a dropdown closes before the click picks anything). A thread-local `WH_CBT` hook refuses Win32 focus to `VistaPopup` windows too. Moves, leave and wheel go through `SendMouseInput`
- A text field in a popup: the page asks with `chrome.vista.popups.focus(name)` (wizkit: a press that focuses something in the popup, or Tab from a Popover's trigger). The hook then lets that one popup window (`keyboardPopup`) have the focus, which activates it, and keys go to its page. The keyboard goes back to the opener's page on `focus(null)`, on hiding or destroying the popup, and on Tab past its ends (`MoveFocusRequested`); only while the popup is the foreground window, so it never pulls vista to the front. Focused while its page has no browser focus, an element fires no focus events, and `document.hasFocus()` there isn't reliable: wizkit tracks which popup has the keyboard itself
- The page places a popup with `chrome.vista.popups.place(name, {x, y, width, height, bleed, raise?})` (CSS px of the top window's viewport; it goes over the popups shown before as it shows, and again when `raise` - a wizkit float pressed) and hides it with `place(name, null)`; hidden, it renders no frames (no rAF), so wizkit empties it and waits two of its frames before hiding, or it would show its old content for a frame when shown again
- Popups are destroyed on navigation, on `close()`, and with their window; a parked panel's popups are hidden and owned by the holder
- Drops: the input window is OLE's drop target (`PopupDropTarget`), forwarding to the WebView through `ICoreWebView2CompositionController3` - a dock tab dragged onto a wizkit float. While a tab or a window is dragged, a popup window under the cursor stands for its owner (`WebView::ownerOfPopup`)
- `AddScriptToExecuteOnDocumentCreated` completes asynchronously: `navigateTo` waits for it (`interopReady`), or the first page could load without `chrome.vista`

### REPL (`src/repl.cpp`, `tools/vistactl.cpp`, `docs/repl.md`)

Lets an agent without MCP drive every window as DevTools would. A window created with `Options::repl = L"<name>"` starts serving `\\.\pipe\vista-<name>` (once per process; windows created before that can't be driven, later ones all can); `vistactl [-n name] <command> [args]` (name defaults to `vista`) sends one command per call (no command: one per stdin line). Commands: `windows`/`select`/`open`/`close`/`quit`, `navigate`/`back`/`forward`/`reload`, `eval`, `snapshot` (accessibility tree with uids, every frame nested, cross-origin ones too), `frames`, `click`/`hover`/`scroll`/`drag`/`fill`/`form`/`type`/`press`/`upload`, `clipboard`, `ime`, `wait` (text, `--selector`, `--js`, `--idle`), `dialog`, `screenshot` (`--screen` from the screen, popup windows included), `console` (`console <#n>`: stack with async parts, objects as JSON), `network`/`request`, `resize`, `downloads`, `window` (native state, minimize/maximize/move/place/focus, monitors), `emulate` (network, CPU, geolocation, permissions, media, timezone, locale, viewport, touch, user agent), raw `cdp`, `events` (buffers any DevTools events), `trace` (performance trace to a file, summarized)
- Wire: message-mode pipe; request = JSON array of strings, reply = `{ok, text}`. One command at a time (`commandMutex`); a window's destructor waits for it (`REPL::detach`)
- All through `CallDevToolsProtocolMethod` on the window's UI thread (`REPL::W::cdp` posts and waits on a future, aborting if the window closes); per-window `DevTools` state (console/network logs from event receivers, snapshot uids) is created in the constructor when the REPL is on, attached in `onReady()`
- Cross-site iframes run in a process of their own: `Target.setAutoAttach` (flatten) attaches each, `prepare` enables the domains in its session, and events carry their session (`ICoreWebView2DevToolsProtocolEventReceivedEventArgs2`). A uid is a `NodeRef` {backend id, session}; `cdp()` takes a session (`CallDevToolsProtocolMethodForSession`); `offsetOf` adds the `<iframe>`'s content box to the frame's coordinates. `eval --frame` uses the frame's default execution context, tracked from `Runtime.executionContextCreated`
- `REPL` is `WebView`'s friend; the commands live in its nested `REPL::W`. Windows have an `id` (1, 2, … in creation order)
- A JS dialog blocks the page: `Page.javascriptDialogOpening` records it, and `cdp()`'s wait throws `Blocked` (not an `Error`, so fallbacks don't retry) until `dialog` answers it; `run()` turns it into success for the command that opened it
- DevTools input reaches the window's own page only, not its popup windows (WebViews of their own: use `--native`, or `eval` the popup's document through `window.open("", "vista-popup:<name>")`); `DOM.getContentQuads` reports iframe content in main-frame coordinates; text nodes have no quads (a range's box is used instead)
- Downloads: `DownloadStarting` is recorded (`downloads`); `downloads to <dir>` sets the path and hides the flyout, and allows `MULTIPLE_AUTOMATIC_DOWNLOADS` (a WebView2 prompt DevTools can't grant)
- `window.open()` gets WebView2's own popup window, outside vista and the REPL: handing it a vista window's view (`put_NewWindow`) aborts the process (`EmbeddedBrowserWebView.dll` breakpoint), as that view lives on another thread
- **Tests**: `test/repl/run.sh` (Git Bash, after a build) checks every command against `test/repl/index.html` in ~10 s; run it after changing the REPL. Otherwise try things with `stories --repl` or `test_main --repl` (`--repl=<name>` for another pipe) and `vistactl`; `vistactl quit` closes it
- **Dock tests**: `test/dock/run.sh` (Git Bash; Python; after a build and `npm run build` in `wizkit/packages/desktop/vista`) runs wizkit's dock demo from a copy of `test_main` in a temp folder (a fresh WebView2 profile, so the demo's saved workspace is left alone), seeds a two-window workspace with iframe panels (`web:<url>` panel ids, `test/dock/frame.html` served on two ports and, from a copy of the demo with it, from the app's own origin) and checks with real drags (`drag --native`) reordering, splitting, docking beside a parent split, iframes not reloaded by tab switches and moves, moving between windows, reloading the main window (no window opened twice), tearing off (across the other window and onto another application too) and back, closing, and the workspace after a restart, in ~15 s. It moves the mouse

### Lifecycle

1. Constructor resolves `webRoot`, spawns UI thread → COM init → `CreateCoreWebView2EnvironmentWithOptions`
2. Environment ready → window created **hidden** → controller created → `WM_READY`
   - `show()` shows it the first time — at `Options::placement`, if any — on the page's `DOMContentLoaded` (its scripts have run, so a page that restores its placement has done so: no jump, no blank flash), on `NavigationCompleted` (a failed load), or after `SHOW_TIMEOUT_MS` (2 s) at the latest; a page's `setPlacement` before then shows it too. It then reports the placement again, since the page may have asked while the window was still unplaced
   - ⚠️ a WebView created in a hidden window stays hidden (`visibilityState` hidden, throttled, never reaching `load` — so `NavigationCompleted` can't be the trigger) until `ctrl->put_IsVisible(TRUE)`; `show()`/`applyPlacement()` call it explicitly because a window shown maximized gets no `WM_SHOWWINDOW`
3. `onReady()`: settings, virtual host mapping, interop injection, host object, resize, flush tasks
4. `join()` blocks until the UI thread exits
5. `close()` force-closes (sets `forceClose`, posts `WM_CLOSE` unless already `closed`) and joins; no-op if the thread was already joined
6. `WM_DESTROY` sets `closed`, quits the loop, closes the controller and releases COM pointers
7. Destructor calls `close()` and unregisters
8. Every `WebView` registers itself in a static registry (`webview.cpp`); windows opened from JS are also **owned** by it. `WebView::joinAll()` joins until no registered window is running (windows opened meanwhile included), then destroys the owned ones — the process lives until the last window closes, not the first

### Key Files

- **src/webview.h/cpp**: `WebView` class, `Options`, constructor/UI thread, task queue, `onReady`
- **src/window.cpp**: window class registration, `WndProc`, non-client sizing, drag
- **src/interop.cpp / interop.js**: JS bridge, web message handling, `MetricsHostObject`
- **src/resources.cpp**: virtual host mapping and resource handler
- **src/repl.h/cpp**, **tools/vistactl.cpp**: the REPL and its client
- **src/capture.h/cpp**: screen pixels in a rect → a DIB section (`captureScreen`, scaled with `HALFTONE`), or a PNG (`captureScreenPng`, WIC)
- **src/logger.h**: global `logger` with levels (`TRACE`..`ERROR`), `std::format`-style messages, narrow and wide strings
- **src/sync.h/cpp**: condition variable wrapper (unused, not compiled)
- **test/main.cpp**: `test_main [--repl[=name]] [webRoot [page]]` — by default opens one window on `https://web.local/index.html` with the hard-coded `webRoot` `D:/Workspace/wizkit/packages/desktop/vista/build` (wizkit's dock demo — build it with `npm run build` there first), then `WebView::joinAll()`. The demo restores its saved workspace (localStorage keys `wk-workspace:vista-dock:*` in the `test_main.exe.WebView2` profile next to the exe) and, on a first run, opens a second window itself
- **test/stories.cpp** (`stories [--repl[=name]] [url]`): opens `http://localhost:3000/stories.html`, `@wizkit/components`' story viewer, served by `npm start` in `wizkit/packages/components` (start it first). Its stories render in a same-origin `<iframe>`. In vista the viewer draws `@wizkit/desktop`'s `TitleBar`, which moves, maximizes and closes the window. It's where wizkit's popups (`Dropdown`, `Menu`, `Popover`, `Tooltip`) are tried out in popup windows
- To drive the pages from scripts: `--repl` and `vistactl` (see REPL above). Or the remote debugging port: run with `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=--remote-debugging-port=9333`; `http://localhost:9333/json/list` lists one page target per window (CDP `Runtime.evaluate` over its websocket)
- **test/example.cpp**: reference showing direct WebView2 API usage (not compiled)
- **web/**: the original plain-HTML demo frontend (`index.html` draws a title bar using `window.chrome.vista`); no longer what `test/main.cpp` shows

## Dependencies (`sdk/`)

- **WebView2 SDK** 1.0.3650.58 — `sdk/webview2/build/native/{include,x64}`, linked statically via `WebView2LoaderStatic.lib`
- **WIL** — `sdk/wil/include`, for `wil::com_ptr<T>` / `wil::unique_cotaskmem_string`
- **rapidjson** — `sdk/rapidjson/include`, git submodule pinned at `24b5e7a` (`https://github.com/Tencent/rapidjson`). After a fresh clone run `git submodule update --init`
- **System libs**: `ole32`, `user32`, `comctl32`, `dwmapi`, `shlwapi`, `crypt32` (base64), `windowscodecs` (PNG), `shcore` (monitor DPI)

## Code Patterns

### Options

```cpp
struct Options {
  int width = 900;
  int height = 750;
  int x = CW_USEDEFAULT;           // physical px
  int y = CW_USEDEFAULT;
  std::wstring webRoot = L"web";  // relative to working directory, or absolute
  std::wstring state = L"null";   // raw JSON → chrome.vista.state
  std::wstring repl;              // non-empty: serves the REPL as \\.\pipe\vista-<repl>
};

auto view = new WebView({.webRoot = L"D:/myapp/html"});
view->navigateTo(L"https://web.local/index.html");
WebView::joinAll();  // or view->join() when no window is opened from JS
```

### Posting Tasks to UI Thread

```cpp
postTask([this, url] {
  view->Navigate(url.c_str());  // runs on the UI thread
});
```

### COM Pointer Management

- Use `wil::com_ptr<T>` for COM interfaces; `.reset()` to release; `try_query<T>()` for newer interface versions
- Avoid manual `AddRef()`/`Release()` (exception: the JS callback `IDispatch` in `MetricsHostObject`, kept alive across the async call)
- WRL `Callback<...>` / `Make<...>` for handlers and host objects

## Important Notes

- **Unicode** build (`-DUNICODE -D_UNICODE`), plus `WIN32_LEAN_AND_MEAN`, `NOMINMAX`
- **Position-independent code** enabled for static-lib + CGO use
- **Formatting**: `.clang-format` in repo root
- **WebView2 interfaces used**: `ICoreWebView2_3` (virtual host), `ICoreWebView2_20` (frame id), `ICoreWebView2_22` (resource filters), `ICoreWebView2Environment14` (process infos)
