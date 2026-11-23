# Unbounded elements: heavyweight surfaces in WebView2

> **Superseded.** Popups are now drawn in popup windows (`popup-windows.md`); nothing in vista or
> wizkit uses unbounded elements, and the test apps no longer set the feature flag. Kept for the record.

Spike of 2026-10-30. Runtime: WebView2 / Edge **156** (`Chrome/156.0.0.0 … Edg/156.0.0.0`), Windows 11
Pro 10.0.26300, windowed hosting (`CreateCoreWebView2Controller`). Adopted for vista's popups (menus,
dropdowns, tooltips) on the understanding that the feature is experimental and may change or go away
in a later runtime.

## What it is

Chromium's experimental Unbounded Element API draws an element in a surface of its own - on Windows a
separate OS popup window - so it can extend past the bounds of the window that hosts the page. In
`third_party/blink/renderer/core/html/html_element.idl`:

```idl
[ContextEnabled=UnboundedElement,CEReactions,Reflect] attribute boolean unbounded;
[ContextEnabled=UnboundedElement,CallWith=ScriptState] Promise<undefined> showUnboundedElement();
[ContextEnabled=UnboundedElement,CallWith=ScriptState] Promise<undefined> hideUnboundedElement();
```

The only platform gating in Chromium is on Android (API 34+, via SurfaceControl reparenting). Nothing
in the source pointed to a Windows implementation. The spike shows there is one, and it works.

## Enabling it

```cpp
WebView::setBrowserArguments(L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb");
```

It must be a **feature** (`--enable-features`), not a Blink runtime flag. Tried one at a time:

| Switch | API exposed |
|---|---|
| `--enable-blink-features=UnboundedElement` | no |
| `--enable-blink-features=UnsafeUnboundedElementOnTheOpenWeb` | no |
| `--enable-blink-features=UnsafeEscapingUnboundedElementOnTheOpenWeb` | no |
| `--enable-experimental-web-platform-features` | no |
| `--enable-features=UnboundedElement` | no |
| `--enable-features=UnsafeEscapingUnboundedElementOnTheOpenWeb` | no |
| **`--enable-features=UnsafeUnboundedElementOnTheOpenWeb`** | **yes** |

With every Blink-flag variant, `document.querySelector(':unbounded')` parses, so the runtime feature is
on. But `showUnboundedElement` and `unbounded` are missing from `HTMLElement.prototype`. They are
`ContextEnabled`, and the page's context is only allowed in by the `…OnTheOpenWeb` feature.

The switch is **process-wide**. All vista windows share one user-data folder, so they share one browser
process, and WebView2 refuses to create an environment whose arguments differ from the running one's.
Hence `WebView::setBrowserArguments()` is a static, set before the first window, not an `Options`
field. A failed environment creation is now logged with its HRESULT. `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS`
is **merged** with it, not substituted for it (verified: the API stayed on with the env var holding only
`--remote-debugging-port`).

## Behaviour

- **Detect** with `"showUnboundedElement" in HTMLElement.prototype`.
- **Attribute:** the element needs the `unbounded` attribute. Until it is shown, the UA stylesheet hides
  it, so no `display: none` of your own is needed (and one would break `show`, which measures the
  element's layout box).
- **User activation:** `showUnboundedElement()` needs transient user activation, i.e. a click or keydown
  handler. `hideUnboundedElement()` does not.
- **Events:** showing fires `beforetoggle`/`toggle` (`closed → open`); hiding fires `toggle`
  (`open → closed`). While shown, the element matches `:unbounded`. Only one element per page can be
  shown: showing another hides the first. The promise resolved in every attempt; it rejects with
  `InvalidStateError` or `NotAllowedError` when a precondition fails.
- **Geometry:** the surface takes the element's bounding box at the moment `show` is called, in viewport
  coordinates. So position the element (e.g. `position: fixed` under its anchor) **before** showing it.
  A `box-shadow` is outside that box and gets clipped. It follows later layout changes of the element
  (moving and resizing it), but **not a move of the window**: see [Window and focus](#window-and-focus).
- **The window:** a top-level `Chrome_WidgetWin_1` owned by the browser process (`msedgewebview2.exe`),
  with style `WS_POPUP | WS_VISIBLE | WS_CLIPSIBLINGS | WS_CLIPCHILDREN` and ex-style
  `WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP`, plus an `Intermediate D3D Window` child from the GPU
  process. Its owner (`GW_OWNER`) is the vista window, so it stays above it and hides when it is
  minimized. It never takes activation, so **keyboard focus stays in the page's window**. Keyboard
  handling belongs to the anchor (e.g. `aria-activedescendant`), not to the popup.
- **iframes:** the API is exposed in a same-origin iframe (the wizkit story viewer's `story.html`
  frame on `http://localhost:3000`), and a surface shown from it is placed correctly relative to the
  frame, past the window's edge.
- **Input:** mouse input on the popup reaches the element in the page's DOM, also on the part outside
  the window: a real click on an item past the window's bottom edge fired that item's `click` handler.

## ⚠️ It leaks GPU memory: blocking for production

Every show leaks memory in the **GPU process**, and nothing gives it back: not hiding, not idling, not
removing the element. Measured with a dropdown story opened and closed 25 times per batch by CDP
clicks, reading the private bytes of `msedgewebview2 --type=gpu-process`:

| Page | Leak per open | Course |
|---|---|---|
| wizkit `Dropdown`, 438×630 px surface (shadow frame) | ~11.5 MB | 90 → 377 → 670 → 958 → 1,059 MB after 100 opens; unchanged after 30 s idle |
| the same without the shadow frame, 384×576 px | ~11 MB | 89 → 372 → 640 MB after 50 opens |
| `web/unbounded.html` (bare page, no iframe, no wizkit), 320×540 px | ~6.6 MB | 67 → 233 → 374 MB after 50 opens |

So it's Chromium's / WebView2's, not the component's, and it hardly depends on what the surface draws
(the shadow made no difference). At around 1 GB the GPU process stops rastering. The page's own
layout and frame rate stay normal (`innerHeight` correct, rAF at 60 Hz), but only the top part of
the window is painted, and the rest stays blank, as does the next popup.

Closing it differently does not help:

| Closing by | Leak per open | Side effect |
|---|---|---|
| `hideUnboundedElement()` | ~6.6 MB (probe page) | none |
| removing and re-adding the `unbounded` attribute | ~3.5 MB | an orphaned popup window stays on screen |
| detaching and re-inserting the element | ~3.5 MB | an orphaned popup window stays on screen |

### The workaround: one surface, never closed

What leaks is the *show*; a shown surface can be moved and resized for free (50 expand/collapse
cycles: GPU 78 → 80 → 79 MB). So wizkit's popup layer (`@wizkit/components` `lib/popup.ts`) is one
unbounded element per document, shown the first time a popup opens and then kept shown. Closing a
popup collapses it to a 1×1 px transparent speck (2×1 physical) instead of hiding it. Measured with
the `Dropdown` story, 100 open/close cycles: **1 show in total, GPU 90 → 108 MB on the first open,
then flat (100–110 MB)**.

Re-measured after the shadow was removed (the surface is now exactly the menu's box): 100 cycles,
1 show, GPU 88 → 97 MB, then flat; 150 opens rotating over three dropdowns, 1 show, 97–101 MB. In
the same session, a **control** that hid the layer before every open (so each open showed a new
surface) leaked as before, 95 → 198 MB over 25 shows, so the measurement does catch a leak.

Two things make it hold:
- **Light dismiss must be cancelled.** A click anywhere outside the surface, or Escape, closes it,
  even the collapsed speck. The dismissal fires `beforetoggle` with `newState: "closed"` and
  `cancelable: true`, and `preventDefault()` keeps it shown. (Without this, every click in the page
  closed the speck and the next open showed it again: 30 shows in 10 cycles, same leak.) The
  `beforetoggle` of a show is not cancelable.
- **Cancelling it swallows Escape.** An Escape dismissal eats the key's `keydown`; the page gets
  only the `keyup`. With the surface kept alive, that holds all the time, popup open or not: an
  app's own Escape handling (a dialog, say) would stop working. A click dismissal, by contrast, is
  followed by the click's `pointerdown`, which the page does get. Order: `beforetoggle`, then
  `pointerdown` for a click, or `keyup` for Escape. The `pointerdown` does not reliably arrive within
  the same task, so a timeout guessed wrong and sent spurious Escapes on clicks. So the layer waits
  for whichever comes first, and on the Escape `keyup` it dispatches an (untrusted) Escape `keydown`
  at the focused element just before the `keyup` goes on. Verified: keydown then keyup on every
  Escape, open or closed, and none on clicks.
- **Move it only while it is collapsed.** Moving a surface while it is expanded, or moving and
  resizing it in the same frame, can leave its content drawn at the old origin: the window is in the
  right place, but the content is offset inside it by exactly the move, up to blank. It looks
  timing-dependent: some moves were fine, some broke. A repaint doesn't fix it; a resize does. So
  the layer moves as a speck, waits two frames, then grows in place, which was 8 out of 8 correct
  across varied targets, and correct on every switch between three dropdowns. It is placed by its
  left edge only: a right-aligned popup growing leftward would be a move, so its left is computed
  from the content's measured width.

Opening itself is cheap: `showUnboundedElement()` resolves in ~3.5 ms, the OS window is on screen
3–15 ms after the click, and handles and USER/GDI objects stay flat. The cost is all in the leak.

## Window and focus

Tested 2026-11-03 on the `Dropdown` story in `stories.exe`, with real input (`SetCursorPos` +
`mouse_event`, `keybd_event`) and the window moved by `SetWindowPos`; one 3840×2160 monitor at 150%.

- **Hover and wheel** work inside the popup: `pointerover` reaches the option under the cursor
  (highlighted), and the wheel scrolls the menu (`wheel` then `scroll` on `.wk-dropdown-menu`).
- **Window deactivated** (another app brought to the front): the page gets `blur`, and the browser
  light-dismisses the surface (`beforetoggle` closed, cancelable). wizkit's `Dropdown` closes on the
  blur; the layer cancels the dismissal and stays shown as its speck.
- **Minimized**: the popup is an owned window, so it hides with the vista window and comes back on
  restore. The page gets `blur` too, so the `Dropdown` has closed by then.
- **Dragged by wizkit's `TitleBar`, or snapped by Win+Arrow**: also a `blur` (the title bar takes the
  focus; Snap Assist takes the foreground), so the popup has closed before the window moves.
- **Moved with the page keeping the focus** (`setPlacement()`, `SetWindowPos`, Win+Shift+Arrow
  across monitors): **the surface stays where it was on screen**, cut off from its anchor. Nothing in
  the page changes: the element's rect is in viewport coordinates.
  - A layout change of the element then moves the surface to the right place, but, moved while
    expanded, its content is drawn offset by exactly the window's move (the glitch under *Move it
    only while it is collapsed*). Collapse, two frames, grow puts it right.
  - The page can only notice the move through `screenX`/`screenY`, and those stay where the window
    was created **unless the host calls `ICoreWebView2Controller::NotifyParentWindowPositionChanged()`**
    on `WM_MOVE`, which vista now does. With it they follow the window on the next frame.
  - So wizkit's popup layer closes an unbounded popup when `screenX`/`screenY` change (checked in the
    same frame loop that follows its anchor), as a native menu closes when its window moves. The next
    open, as a speck, lands in the right place.
  - Without the notification the surface (and a `<select>`'s list) still opens in the right place
    after a move: Chromium places popups from the window's actual position. It is only the page's
    view of where the window is that goes stale.
- **The speck stays behind** where the last popup was: a transparent 2×2 px owned window, which
  takes the mouse input on those pixels. It moves along on the next open.

### Not yet tested

- Monitors with different DPI (one monitor only here), and dragging the window across them.
- A regular Edge or Chrome browser. The stories run there too; wizkit's popup layer feature-detects
  `showUnboundedElement` and falls back to an in-page popover, but that path was not tried in a browser.

## How to reproduce

```sh
build/bin/Debug/test_main.exe D:/Workspace/vista/web unbounded.html
```

`web/unbounded.html` has a button that opens a 13-item menu taller than the window, and logs support,
`toggle` events, item clicks and rejections. To script it, run `stories --repl` and use `vistactl` (docs/repl.md). DevTools mouse input reaches
the popup, also past the window's edge: a `vistactl click` on an option below the window fires its
`click` (re-tested 2026-11-03 - the spike had found otherwise, sending CDP clicks at the page widget
from outside).

## Sources

- [content/child/runtime_features.cc](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/content/child/runtime_features.cc): the feature names, the Android gating
- [core/html/html_element.idl / .cc](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/third_party/blink/renderer/core/html/html_element.cc): the API and its preconditions
