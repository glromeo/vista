# Popup windows: popups past the window's bounds

A menu, a dropdown's list, a popover or a submenu may need to reach past the window's edge. vista draws
them in **popup windows the page opens itself**: windows of their own whose document belongs to the page,
so the page moves the popup's live DOM into it. wizkit's popup layer (`@wizkit/components`, `lib/popup.ts`)
does this whenever `chrome.vista.popups` is there. Without it, the popup stays in the page as a popover.

## How a page gets one

```js
const popup = window.top.open("about:blank", "vista-popup:" + name, "popup");
popup.document.body.append(content);  // the same nodes: listeners and state go with them
chrome.vista.popups.place(name, {x, y, width, height, bleed});  // shown there
chrome.vista.popups.place(name, {..., raise: true});            // and brought over the others
chrome.vista.popups.place(name, null);                          // hidden
```

- The page calls `window.open` from the top window, with a name that starts with
  `chrome.vista.popups.prefix` (`"vista-popup:"`) and the URL `about:blank`.
  - vista's `NewWindowRequested` handler gives the request a WebView of its own (`put_NewWindow`).
  - Every other `window.open` is left to WebView2.
  - No user activation is needed.
- The popup is same-origin and runs in the same renderer process. The opener reaches its DOM
  synchronously.
- Constructed style sheets belong to one document, so each popup gets copies. Linked and inline sheets
  are imported.
- `place` takes CSS px of the top window's viewport.
  - `x`, `y`, `width` and `height` are the content's box.
  - `bleed` is the room around it, for what the content draws past its box (a shadow, a popover's
    arrow). The page lays the content out `bleed` px into the popup's document.
  - `place` brings the popup up over those shown before, so a submenu goes over its menu. Moving a popup
    keeps its stacking, unless `raise` is set: then it comes over the others again (a float pressed).
- A hidden popup renders no frames: no `requestAnimationFrame`, no `ResizeObserver`. Synchronous layout
  (`offsetWidth`, `getBoundingClientRect`) still works. Shown again, it would show its last frame until
  it draws a new one. So wizkit empties a popup and waits two of its frames before hiding it.
- The page keeps a popup window per depth (root, submenu, sub-submenu) between popups. Closing it
  (`popup.close()`, or the page going away) destroys it.
- Floats get a popup window each (`<realm>-float-<id>`): a wizkit `DockLayout`'s floating stacks, as many
  as there are, shown together. wizkit raises one when it is pressed, and keeps it where it is on the
  screen as the page's window moves (it watches `screenX`/`screenY` and moves the float the other way).
- Tooltips get a popup window of their own (`<realm>-tip`), so a tooltip over an open menu leaves the
  menu's windows alone. wizkit places it beside its trigger by script, on the side asked for, and flips
  it where the screen's work area has no room.

## The windows (`src/popup.cpp`)

Each popup is two frameless top-level windows of class `VistaPopup`, on the opener's UI thread.

**The popup window draws.**
- Its WebView is visually hosted: a `CompositionController` whose root visual sits in a DirectComposition
  visual of the window. Its background is transparent, so the popup is per-pixel transparent over what is
  under it.
- Styles: `WS_EX_LAYERED | WS_EX_TRANSPARENT`, so the mouse goes through all of it. Also
  `WS_EX_NOREDIRECTIONBITMAP`, `WS_EX_NOACTIVATE` and `WS_EX_TOOLWINDOW`.
- It is owned by the opener's root window (for a parked panel, by the holder), so it stays over that
  window and goes with it.
- Its rasterization scale is the opener's, and it doesn't follow its own monitor's.

**The input window is over the content only.**
- It is owned by the popup window. It draws nothing and takes the mouse for the WebView.
- A hit-test can't do this. `WM_NCHITTEST` returning `HTTRANSPARENT` hands the mouse on only to windows
  of the same thread. The opener's page is drawn in the browser's process, so a click in the bleed was
  lost.

**Drops.** A visually hosted WebView has no window of its own for OLE to drop on, so it gets no HTML
drag events by itself. The input window is registered (`RegisterDragDrop`) with a `PopupDropTarget`
that hands each `IDropTarget` call to the WebView (`ICoreWebView2CompositionController3::DragEnter`,
`DragOver`, `DragLeave`, `Drop`), the point in the popup window's client px. A dock tab dragged onto a
float is then the float's page's to take. While a tab is dragged, a popup window under the cursor
stands for the window that owns it (`WebView::ownerOfPopup`): it holds that window's panels, and it
isn't another application's - the drag image's window doesn't take the drop there.

**Neither window takes the activation or the focus**, so the keyboard stays in the opener's page:
- Both have `WS_EX_NOACTIVATE`, and `MA_NOACTIVATE` on a click.
- **Button presses go to the popup's page through DevTools** (`Input.dispatchMouseEvent`). Through
  `SendMouseInput`, a press makes the browser focus the popup's WebView internally, whatever Win32 does.
  The opener's page then blurs, and a dropdown closes on that blur before the click picks anything.
  - This only happens on the first press into a fresh popup. After that the browser counts the popup as
    focused already.
  - Sent through DevTools, the page sees the same `pointerdown`/`mousedown`/`mouseup`/`click`, and
    `dblclick` from the click count.
- Moves, leave and the wheel go through `SendMouseInput`. A press captures the mouse until every button
  is up, so a drag (a scrollbar's thumb) may leave the popup.
- A thread-local `WH_CBT` hook refuses Win32 focus to `VistaPopup` windows. If the popup's WebView ever
  reports `GotFocus`, the focus goes back to the opener.

**When popups go:**
- On navigation, the opener's popups are destroyed. The page also closes them on `pagehide`.
- They are destroyed with their window, and when the page closes them.
- When a panel moves to another window, its popups are hidden and owned by the window showing it now.

## The keyboard

The opener's page keeps the keyboard, and menus and lists are driven from their trigger
(`aria-activedescendant`). A popup's page takes the keyboard only when its page asks, with
`chrome.vista.popups.focus(name)`:
- The CBT hook then lets that one popup window, `keyboardPopup`, have the focus. Getting it activates
  that window, and keys go to its page. The opener's window is inactive meanwhile, and its page blurred.
- `focus(null)` gives the keyboard back to the opener's page, where the trigger still has the focus.
  Hiding or destroying the popup does too, and so do Tab past its last field or Shift+Tab before its
  first (`MoveFocusRequested`).
- The keyboard goes back only while the popup is the foreground window. If the user has gone to another
  application, vista isn't brought to the front.

wizkit asks for the keyboard in two cases:
- a press in a popup window that focuses something there (a text field, a button)
- Tab from a Popover's trigger to its first field or button (`focusWithin`)

It gives the keyboard back when:
- nothing in the popup has the focus any more (Enter commits a `TextField` and leaves it)
- Shift+Tab leaves the popover's first stop
- the popup closes

Focused while its page has no browser focus, an element fires no focus events, and that page's
`document.hasFocus()` can't be trusted to say whether it has the keyboard. wizkit tracks which popup
has it, and clears that on the popup window's `blur`.

## Measured (WebView2 runtime 157, in the stories app)

- GPU memory, with this design: 300 cycles each showing a menu, its submenu and that one's submenu - 900
  popup shows - and closing them left the GPU process flat: 54.1 MB dedicated before and 53.6 MB after,
  private bytes 105.9 MB to 107.6 MB, with one renderer throughout.
- From a dock panel (a native view, a WebView of its own), in the vista dock example:
  - the dropdown's list opens past the dock window's edge, and a real click picks an option
  - the panel dragged into the other window carries its popup window along, now owned by that
    window; the list opens under the control there and a click picks an option
  - the panel's keyboard drives the list
- In the standalone spike (a windowed WebView, before visual hosting):
  - a popup was ready about 9 ms after `window.open`, with no new renderer process
  - GPU memory stayed flat over 100 hide/show cycles. Unbounded elements leaked 6–11 MB per show
- Real input (`SendInput`) on a dropdown:
  - hover tracks the active option
  - the wheel scrolls the list
  - the first click on a fresh popup picks the option, closes the dropdown and leaves focus on the
    control (no blur in the page)
  - this held after reloads too
- Three levels of submenu: each in its own popup window beside its item. A click three levels down picks
  the item, and focus goes back to the trigger.
- Reopening shows no stale frame. Sampled about every 15 ms from before the press, the first frame
  with the list already shows the new selection.
- A popover's arrow and shadow draw in the bleed. A click in the bleed reaches the trigger under it.
- Real keys:
  - Menus with three levels of submenu: Down, Right and Left moved through them, and Enter picked the
    item.
  - Dropdown: Down, End, Home and typing to jump each moved the active option, and Enter picked it.
    Focus stayed on the trigger throughout.
  - Popover with a `TextField` and a Done button:
    - a click or Tab put the keyboard in the field, and typing went there
    - Enter committed the text, and Escape inside the field closed the popover
    - Shift+Tab went back to the trigger, and Tab past Done gave the keyboard back
    - Enter on Done closed the popover, and the trigger then had the keys again
- Reload with a popup open: the popup is destroyed and no `VistaPopup` windows are left. The next popup
  opens fresh.
- Tooltips, in the tooltip story and over an open menu:
  - above and after their trigger, past the story's frame
  - shown over an open menu, the menu stays open
  - a dark panel's tokens carried into the tooltip's window
- Not tried here: an IME (the machine has only en-GB input), and mixed DPI (it has one monitor).

## Limits

- **Keyboard:** see "The keyboard" above. Keyboard-only users reach a Popover's fields with Tab from its
  trigger; a Menu's or Dropdown's items stay driven from the trigger, which keeps the keyboard.
- **Mixed DPI:** a popup on another monitor than its window keeps the window's scale. Not tried yet.
- **Floats:** dragging a tab out of a float's window (a drag that starts in a popup) is not tried yet.
- **IME:** composition in a popup's text field goes through the popup's own WebView once it has the
  keyboard. Not tried yet.
- **The bleed hides nothing under it from the mouse,** but it does draw over it: 32 px all round in wizkit.
- The REPL's DevTools input and `screenshot` reach the window's own page only. `--native` input and
  `screenshot --screen` reach popup windows. `eval` reaches a popup's document through
  `window.open("", "vista-popup:<name>")`.
