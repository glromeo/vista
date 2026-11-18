# The REPL: driving a vista app from an agent

An agent that can run shell commands, but has no MCP (or no Chrome DevTools MCP), can drive every
window of a vista app much as DevTools would: run script, read the accessibility tree, click and type,
take screenshots, read the console and the network log.

```sh
build/bin/Debug/stories.exe --repl &     # test_main takes --repl too
vistactl snapshot                        # waits for the app's pipe, up to 10 s
vistactl click 16
vistactl wait "value: 3"
vistactl screenshot                      # prints the PNG's path
```

## How it works

- An app turns it on for a window it creates: `new WebView({.repl = L"<name>"})` starts serving
  `\\.\pipe\vista-<name>`. Off by default. Once per process: from then on every window can be driven,
  those the page opens included; windows created before can't. Only local clients of the same user can
  connect (the pipe's default security, remote clients rejected). `stories` and `test_main` set it
  with `--repl` (name `vista`) or `--repl=<name>`.
- `vistactl [-n <name>] [--wait <s>] <command> [args...]` sends one command and prints the reply: on
  stdout with exit code 0, or `error: ...` on stderr with exit code 1; 2 if no app serves the pipe. The
  name defaults to `vista`. With no command, it reads one command per line
  from stdin: an interactive REPL, or a script piped in. There, what follows `eval`, `type`, `wait`,
  `fill <el>` and `cdp <method>` is passed as written, quotes included.
- Wire format, for clients other than vistactl: the pipe is in message mode; a request is a JSON array
  of strings (the command's words), a reply `{"ok": bool, "text": string}`. A connection may send any
  number of requests, one at a time. Commands run one at a time across connections.
- Everything goes through WebView2's own DevTools protocol (`CallDevToolsProtocolMethod`, and event
  receivers for the console and network logs), on each window's UI thread: no remote debugging port,
  and nothing changes for an app that doesn't enable it.

## Commands

`vistactl help` lists them. A command goes to the selected window (`*` in `windows`), or to window N
with a leading `@N`: `vistactl @2 snapshot`.

| | |
|---|---|
| `windows`, `select <N>` | the windows, by number; commands go to window N from now on |
| `open [url] [--width W --height H]`, `close`, `quit` | a new window (selected, sized in CSS px); close this one; close all |
| `navigate <url>`, `back`, `forward`, `reload` | and wait for the page to load |
| `eval [--on <el> \| --frame <f>] <code>` | script in the main frame, as the DevTools console runs it: top-level `await`, user activation (so `showUnboundedElement()` works). Prints the result as JSON. With `--on`, `<code>` is a function called with the element; with `--frame`, it runs in that frame (its number in `frames`, or a part of its URL), cross-origin ones included |
| `snapshot` | the accessibility tree, a `[uid]` per node, every frame nested in place under its `<iframe>`: same-origin, cross-origin, and cross-site ones in a process of their own |
| `frames` | the frames, numbered, nested; cross-origin ones marked, and those in a process of their own: what `--frame` takes |
| `click <el> [--double] [--right]`, `hover <el>`, `scroll <el> <dy> [dx]`, `drag <el> <el>` | mouse input |
| `fill <el> <text>`, `type <text>`, `press <key> [count]` | replace a field's text, pick a `<select>` option, or click a checkbox or radio button to `true`/`false` (`on`/`off`, `yes`/`no`, `1`/`0`); insert text at the focus; keys and shortcuts: `Enter`, `Escape`, `ArrowDown`, `Control+A`, `Shift+Tab` |
| `form <el> <value> [<el> <value> ...]` | `fill` for each pair |
| `clipboard`, `clipboard set <text>` | the system clipboard's text - the user's, shared with every app. With `press Control+C`/`Control+V`, copy and paste |
| `ime <text>`, `ime commit [text]`, `ime cancel` | compose text as an input method does (`compositionstart`, `compositionupdate`), then insert it (`compositionend`) or drop it |
| `upload <el> <file> [file...]` | set the files of an `<input type=file>` (`change` fires); vistactl makes the paths absolute against its own directory |
| `wait [--gone] [--timeout ms] <text>` | until the text is in the page, iframes included (or gone) |
| `wait [--gone] --selector <css>` | until an element matching it is visible (`checkVisibility()`), same-origin iframes included (or none is) |
| `wait [--gone] [--frame <f>] --js <expression>` | until the expression is truthy (or falsy), in the main frame or that one; `await` works. While it throws, it's neither: the last error is reported on timeout |
| `wait --idle [--quiet ms]` | until no request is pending and none started or ended for 500 ms, counted from the wait's start; EventSources and WebSockets don't count |
| `dialog`, `dialog accept [text]`, `dialog dismiss` | the `alert`/`confirm`/`prompt`/`beforeunload` dialog the page is blocked on; answer it (a prompt accepted without text answers its default) |
| `screenshot [file] [--full] [--on <el>] [--screen]` | a PNG, by default in `%TEMP%`; `--screen` takes the screen's pixels |
| `console [--clear]` | console messages, exceptions (thrown objects previewed), navigations, dialogs, downloads: one line each, by number |
| `console <#n>` | one in full: its whole text (an Error's stack), its stack trace with the async parts (`-- setTimeout --`), and each object argument as JSON, read from the page while it lives |
| `network [--filter s] [--clear]`, `request <#n> [--full]` | the requests; one, with its response body |
| `downloads [--clear]` | the downloads (the last 100): state, bytes, type, URL, file |
| `downloads wait [--timeout ms]` | until the next download not yet waited for has finished (a click's may not have started yet); each is returned once |
| `downloads to <folder>\|default` | where the next downloads go, without WebView2's download flyout, named as the page meant (`data.json`, then `data (1).json`); a page's second download is allowed rather than prompting. `default`: back to WebView2's folder and flyout |
| `resize <w> <h>` | the page's size in CSS px |
| `window` | the native window: state (normal, maximized, minimized; hidden; foreground), normal placement, DPI, monitor |
| `window minimize\|maximize\|restore\|focus`, `window monitors` | as the page's `chrome.vista` calls do; `focus` brings it to the front (restoring it if minimized); the monitors with their work areas and DPI |
| `window move <x> <y>`, `window place <x> <y> <w> <h> [--maximized]` | physical px of the virtual screen, as `chrome.vista.setPlacement()`: the page gets the new placement; refused on no monitor |
| `emulate`, `emulate reset` | the DevTools overrides in force; all off |
| `emulate network offline\|slow-3g\|fast-3g\|slow-4g\|fast-4g\|none` | Chrome DevTools' presets; or `--latency ms --down kbps --up kbps`. Only for real network requests: the app's `https://web.local/` files aren't throttled |
| `emulate cpu <slowdown>\|none` | e.g. `4`: four times slower |
| `emulate geolocation <lat> <lon> [accuracy]\|none` | grants the permission too, or WebView2 prompts the user |
| `emulate permission <name> granted\|denied\|prompt`, `emulate permission none` | a permission for every origin (`notifications`, `camera`, `clipboard-read`...), so that WebView2 doesn't prompt; `none` resets them |
| `emulate media dark\|light\|reduce\|print\|screen\|<feature>=<value> ...\|none` | `prefers-color-scheme`, `prefers-reduced-motion`, the media type, any media feature; they add up until `none` |
| `emulate timezone <id>\|none`, `emulate locale <id>\|none` | `Asia/Tokyo`; `de-DE` (Intl's default locale) |
| `emulate viewport <w>x<h> [--dpr k] [--mobile]\|none` | device metrics; with `--mobile` a page without a viewport meta tag lays out 980 px wide, as on a phone |
| `emulate touch on\|off`, `emulate useragent <string>\|none` | |
| `cdp <Domain.method> [json]` | any DevTools protocol method, for the rest |
| `events listen <Domain.event> ...`, `events stop [...]` | buffer DevTools events (the last 1000), for what `cdp` starts: `events listen Animation.animationStarted` then `cdp Animation.enable`. `stop` with no names stops them all |
| `events [--filter s] [--full] [--clear]` | the buffered events, `#n Domain.event {params}`, params cut at 300 characters without `--full` |
| `trace start [--categories c,-d,...] [--screenshots]` | record a performance trace: by default the categories Puppeteer records, plus `loading`; `--screenshots` adds the frames |
| `trace stop [file]` | write it (by default in `%TEMP%`), to open in DevTools' Performance panel or ui.perfetto.dev, and summarize it: span, first and largest contentful paint and layout shift (when a navigation is in it), the main threads' long tasks (50 ms or more) and the time they blocked |
| `sleep [ms]` | for scripts, in shells that can't sleep |

`<el>` is a uid from the **last** snapshot (a new snapshot renumbers), a CSS selector (looked up in
same-origin iframes too), or `x,y` in CSS px of the viewport. A uid stays valid as long as its DOM node
lives. Uids reach into every frame, cross-origin ones included; selectors don't, as the page's script
can't look into a cross-origin frame - take a snapshot, or `eval --frame`.

## Tests

`test/repl/run.sh [bin dir]` (Git Bash, after a build) starts `test_main --repl=repl-test` on
`test/repl/index.html` and checks every command through vistactl, in about 10 s - cross-origin frames
too, serving `test/repl` on ports 18431 and 18432 with Python (skipped without it). It prints each failure
and exits 1 on any.

## Notes

- Input goes through DevTools (`Input.dispatchMouseEvent` / `dispatchKeyEvent`), hit-tested in the page,
  so it doesn't need the window in front. It reaches an **unbounded popup** too, even past the window's
  edge (verified on Edge 156: a click on an option below the window fired its `click`). `--native` on
  `click`, `hover`, `scroll` and `drag` sends real mouse input to that point on screen instead, bringing
  the window to the front first (with an Alt tap, which the page sees as a keystroke). A native `drag`
  moves a few px before heading for its target, as a hand does: an OS drag whose first move already
  leaves the window never starts.
- `screenshot` (DevTools) shows an open unbounded popup where it is in the page, clipped to the
  viewport. `--screen` captures from the screen the window's client area and every visible window it
  owns - so an unbounded popup past the window's edge - and whatever covers them.
- A dialog blocks the page. The command that opened it succeeds, saying so; from then on every command
  that needs the page fails at once (rather than timing out) until `dialog` answers it. Dialogs are
  logged in `console` too.
- `wait`'s options come before its text or expression: what follows is taken as written.
- Overrides belong to the window's DevTools session: they hold across navigations and reloads, until
  turned off or the window closes. WebView2's own prompts (permissions) are outside the page, like its
  dialogs' were: DevTools input can't answer them, so grant permissions first with `emulate permission`.
- `window.open()` opens WebView2's own popup window, not a vista window: it isn't listed in `windows`
  and can't be driven. A vista window can't host it instead: WebView2 aborts the process when a popup is
  handed a view created on another thread (`put_NewWindow`), and each vista window has its own.
- Without `downloads to`, a page's second download prompts the user ("Download multiple files"), in
  WebView2's UI, out of DevTools' reach.
- A minimized window's page keeps running (`visibilityState` stays `visible`), but its view is shrunk
  with the window: screenshots of it are a sliver.
- vistactl makes the files `upload`, `screenshot` and `trace stop` name absolute against its own
  directory; the app's working directory is another.
- Cross-origin frames: a same-site one (another port of the same host, say) runs in the page's process
  and DevTools sees it from the page's session; a cross-site one runs in a process of its own, with a
  session of its own, which the REPL attaches to as it appears (`Target.setAutoAttach`). Commands on an
  element there go to its session, its coordinates offset by where its `<iframe>` is; mouse and keyboard
  input go through the page, which routes them. Its console messages, requests and dialogs are logged
  with the page's.
- `events` only sees what happens after `events listen`. Events from a cross-site iframe's session
  are untested.
- The console and network logs start when the window's view is ready and keep the last 1000 entries.
  Response bodies are kept by the browser for a while only: an old request's may be gone.
- A text node from a snapshot (`StaticText`) is clicked at the middle of its text.
- Windows created before the REPL was started are listed but can't be driven.
- `eval` runs in the main frame unless given `--frame`; a same-origin iframe is also reachable
  through `document.querySelector("iframe").contentDocument`, or with `--on` and an element in it.
