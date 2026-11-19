#!/usr/bin/env bash
# test/dock/run.sh [bin dir] [demo dir] - wizkit's docking layout as vista runs it: windows of docked
# panels, some of them web pages in iframes. Starts test_main on wizkit's dock demo with a workspace
# it seeds, drives it through vistactl with real mouse drags (--native: OS drag and drop, through
# iframes and between windows) and checks each feature. Git Bash on Windows, Python for the pages;
# build vista first, and the demo (npm run build in wizkit/packages/desktop/vista).
#   test/dock/run.sh
#   test/dock/run.sh build/bin/Release D:/Workspace/wizkit/packages/desktop/vista/build
# test_main runs from a copy in a temporary folder: WebView2 keeps its profile next to the exe, so the
# test starts from a fresh one and leaves the demo's saved workspace alone. The demo is served from a
# copy there too, with test/dock/frame.html beside it: the page docked from the app's own origin. It moves the mouse and
# brings its windows to the front: leave the mouse alone while it runs.
# Prints each failure, and a count; exits 1 on any failure.
set -u
cd "$(dirname "$0")/../.."
BIN=$(realpath "${1:-build/bin/Debug}")
DEMO=${2:-D:/Workspace/wizkit/packages/desktop/vista/build}
PAGES=$(cygpath -w "$PWD/test/dock")
TMP=$(mktemp -d)
cp "$BIN/test_main.exe" "$TMP/"
cp -r "$DEMO" "$TMP/web" && cp test/dock/frame.html "$TMP/web/"
WEB=$(cygpath -m "$TMP/web")
V=("$BIN/vistactl.exe" -n dock-test)
A_PORT=18441  # Page A, docked in the main window
B_PORT=18442  # Page B, in the other one
# Page C, beside it, is served with the app: https://web.local/frame.html

PY=$(command -v python || command -v python3) || { echo "needs Python, to serve the docked pages"; exit 1; }
SERVERS=()
for port in $A_PORT $B_PORT; do
  "$PY" -m http.server $port --bind 127.0.0.1 --directory "$PAGES" >/dev/null 2>&1 &
  SERVERS+=($!)
done
APP=
start() {
  "$TMP/test_main.exe" --repl=dock-test "$WEB" index.html >>"$TMP/app.log" 2>&1 &
  APP=$!
}
cleanup() {
  "${V[@]}" --wait 1 quit >/dev/null 2>&1
  [[ -n $APP ]] && wait "$APP" 2>/dev/null
  for s in "${SERVERS[@]}"; do kill "$s" 2>/dev/null; done
  # the browser process lets go of the profile a moment after the app exits
  for i in $(seq 20); do rm -rf "$TMP" 2>/dev/null && break; sleep 0.25; done
}
trap cleanup EXIT

passed=0
failed=0
report() {  # name, ok, output, expected
  if [[ $2 == 1 ]]; then
    passed=$((passed + 1))
  else
    failed=$((failed + 1))
    printf 'FAIL %s\n  expected: %s\n  got: %s\n' "$1" "$4" "$(head -c 600 <<<"$3")"
  fi
}
# on <window> <vistactl args...>: a command to that window
on() { local w=$1; shift; "${V[@]}" "@$w" "$@"; }
# ok <name> <expected substring> <window> <vistactl args...>: succeeds, printing that
ok() {
  local name=$1 expected=$2 w=$3
  shift 3
  local out
  out=$(on "$w" "$@" 2>&1)
  local status=$?
  report "$name" "$([[ $status == 0 && $out == *"$expected"* ]] && echo 1)" "$out" "$expected"
}
# until_ok <name> <expected substring> <window> <vistactl args...>: as ok, retried for 3 s - for what
# follows a drop, a click or a window opening
until_ok() {
  local name=$1 expected=$2 w=$3
  shift 3
  local out i
  for i in $(seq 30); do
    out=$(on "$w" "$@" 2>&1)
    [[ $? == 0 && $out == *"$expected"* ]] && break
    sleep 0.1
  done
  report "$name" "$([[ $out == *"$expected"* ]] && echo 1)" "$out" "$expected"
}

# a window's layout in one line: row(...)/col(...) of [tabs], * on the active one, a page as webPORT,
# the app's own as webLocal
SHAPE='(function s(n) {
  n ??= document.querySelector(".wk-dock-layout > [data-node]");
  if (n.classList.contains("wk-dock-stack")) return "[" + [...n.querySelectorAll(":scope > header .wk-dock-tab")]
    .map(t => (t.classList.contains("active") ? "*" : "") + t.dataset.panel.replace(/^web:.*:(\d+)\/.*$/, "web$1").replace(/^web:https:\/\/web\.local\/.*$/, "webLocal")).join(",") + "]";
  return (n.classList.contains("row") ? "row(" : "col(") + [...n.children].filter(c => c.dataset.node).map(c => s(c)).join(" ") + ")";
})()'
shape() { until_ok "$1" "\"$3\"" "$2" eval "$SHAPE"; }
# xy <window> <selector> [fx fy]: a point of an element, as a fraction of its box, in the viewport
xy() {
  on "$1" eval "(() => { const r = document.querySelector('$2').getBoundingClientRect();
    return Math.round(r.left + r.width * ${3:-0.5}) + ',' + Math.round(r.top + r.height * ${4:-0.5}); })()" | tr -d '"'
}
# xy_from <from window> <window> <selector> [fx fy]: that point in another window, in the viewport of
# the first - for a drag between windows. The windows' frames are alike, so screenX/Y line them up
xy_from() {
  local o p
  o=$(on "$1" eval '[screenX, screenY].join(",")' | tr -d '"')
  p=$(on "$2" eval "[screenX, screenY].join(',')" | tr -d '"')
  local q
  q=$(xy "$2" "$3" "${4:-0.5}" "${5:-0.5}")
  echo "$(( ${q%,*} + ${p%,*} - ${o%,*} )),$(( ${q#*,} + ${p#*,} - ${o#*,} ))"
}
drag() { on "$1" drag "$2" "$3" --native >/dev/null; }
tab() { echo ".wk-dock-tab[data-panel=\"$1\"]"; }
body() { echo ".wk-dock-stack:has(.wk-dock-tab[data-panel=\"$1\"]) > .wk-dock-body"; }
PAGE_A="web:http://127.0.0.1:$A_PORT/frame.html"
PAGE_B="web:http://127.0.0.1:$B_PORT/frame.html"
PAGE_C="web:https://web.local/frame.html"
# frame <window> <port, or web.local>: the frame showing a page, by its number in `frames`
frame() { on "$1" frames | grep -m1 "$2/frame.html" | awk '{print $1}'; }
# what a page says: when it loaded, and what its field holds
page() { on "$1" eval --frame "$(frame "$1" "$2")" 'loadedAt + " " + document.getElementById("field").value' | tr -d '"'; }
# on_screen <window>: whether all of it is within its screen's work area
ON_SCREEN='screenX >= screen.availLeft && screenY >= screen.availTop && screenX + outerWidth <= screen.availLeft + screen.availWidth + 1 && screenY + outerHeight <= screen.availTop + screen.availHeight + 1 || [screenX, screenY, outerWidth, outerHeight, screen.availLeft, screen.availTop, screen.availWidth, screen.availHeight].join()'
others() { "${V[@]}" windows | grep -v '^\*' | awk '{print $1}'; }

# --- the seeded workspace: two windows side by side, each with a page among its panels
start
ok "the demo loads" found 1 wait --timeout 20000 --selector .wk-dock-tab
# a first run opens a second window, which the seeded workspace replaces
until_ok "...and opens its second window" "  2 " 1 windows
on 2 close >/dev/null
SEED=$(on 1 eval "(() => {
  const P = 'wk-workspace:vista-dock:';
  Object.keys(localStorage).filter(k => k.startsWith(P)).forEach(k => localStorage.removeItem(k));
  let n = 0;
  const st = (panels, active) => ({kind: 'stack', id: 'stack-' + ++n, panels, active: active ?? panels[0].id});
  const sp = (direction, children, sizes) => ({kind: 'split', id: 'split-' + ++n, direction, children, sizes: sizes ?? children.map(() => 1 / children.length)});
  const p = (id, title) => ({id, title});
  const main = sp('row', [
    st([p('files', 'Project'), p('$PAGE_A', 'Page A'), p('terminal', 'Terminal')], '$PAGE_A'),
    sp('column', [st([p('main', 'main.tsx'), p('readme', 'README.md')]), st([p('process', 'Process')])], [0.7, 0.3]),
    st([p('chart', 'Chart')])
  ], [0.35, 0.45, 0.2]);
  const other = sp('column', [st([p('outline', 'Outline'), p('$PAGE_B', 'Page B')], '$PAGE_B'), st([p('console', 'Console'), p('preview', 'Preview'), p('$PAGE_C', 'Page C')])]);
  // side by side in the upper part of the screen, the desktop showing below them for a tear-off
  const k = devicePixelRatio, left = screen.availLeft * k, top = screen.availTop * k;
  const width = Math.round(screen.availWidth * k * 0.42), height = Math.round(screen.availHeight * k * 0.55);
  const at = x => ({x: Math.round(left + x), y: Math.round(top + screen.availHeight * k * 0.05), width, height, maximized: false});
  const save = (id, layout, placement) => localStorage.setItem(P + id, JSON.stringify({version: 1, layout, state: {terminal: 5}, placement}));
  const one = at(screen.availWidth * k * 0.04), two = at(screen.availWidth * k * 0.04 + width + screen.availWidth * k * 0.03);
  save('main', main, one);
  save('w2', other, two);
  setTimeout(() => location.reload(), 50);
  return one.x + ',' + one.y;
})()" | tr -d '"')
ok "the page loads again, restoring the seeded workspace" found 1 wait --timeout 20000 --selector "$(tab "$PAGE_A")"
until_ok "...reopening the other window" "  3 " 1 windows
W2=3

# --- restored
shape "the main window's layout is restored" 1 "row([files,*web$A_PORT,terminal] col([*main,readme] [*process]) [*chart])"
shape "...and the other window's" $W2 "col([outline,*web$B_PORT] [*console,preview,webLocal])"
ok "...where it was" "normal $SEED" 1 window
until_ok "Page A loads in its panel" ":$A_PORT/frame.html" 1 frames
until_ok "Page B in the other window" ":$B_PORT/frame.html" $W2 frames

# --- a reload of the main window doesn't open the other one again: it asks which are open first
on 1 reload >/dev/null
ok "the main window reloads" found 1 wait --timeout 20000 --selector "$(tab "$PAGE_A")"
sleep 1
report "...and opens no window again" "$([[ $(others | tr '\n' ' ') == "$W2 " ]] && echo 1)" "$("${V[@]}" windows)" "the main window and $W2"
shape "...keeping its layout" 1 "row([files,*web$A_PORT,terminal] col([*main,readme] [*process]) [*chart])"
until_ok "...and its page" ":$A_PORT/frame.html" 1 frames
on 1 eval --frame "$(frame 1 $A_PORT)" 'document.getElementById("field").value = "typed"' >/dev/null
A_LOADED=$(page 1 $A_PORT)
ok "...and holds what was typed" "typed" 1 eval --frame "$(frame 1 $A_PORT)" 'document.getElementById("field").value'

# --- within a window
drag 1 "$(xy 1 "$(tab terminal)")" "$(xy 1 "$(tab files)" 0.2)"
shape "a tab dragged along its tab bar goes where it is dropped" 1 "row([*terminal,files,web$A_PORT] col([*main,readme] [*process]) [*chart])"
on 1 click "$(tab "$PAGE_A")" >/dev/null
shape "a click on a tab shows its panel" 1 "row([terminal,files,*web$A_PORT] col([*main,readme] [*process]) [*chart])"
ok "...and a page shown again was not reloaded" "$A_LOADED" 1 eval --frame "$(frame 1 $A_PORT)" 'loadedAt + " " + document.getElementById("field").value'

drag 1 "$(xy 1 "$(tab readme)")" "$(xy 1 "$(body "$PAGE_A")")"
shape "a tab dropped on a page joins its stack (the page doesn't take the drop)" 1 "row([terminal,files,web$A_PORT,*readme] col([*main] [*process]) [*chart])"
ok "...the page, hidden, still loaded" "$A_LOADED" 1 eval --frame "$(frame 1 $A_PORT)" 'loadedAt + " " + document.getElementById("field").value'

on 1 click "$(tab "$PAGE_A")" >/dev/null
drag 1 "$(xy 1 "$(tab "$PAGE_A")")" "$(xy 1 "$(body chart)" 0.5 0.85)"
shape "a tab dropped near a stack's edge splits it" 1 "row([*terminal,files,readme] col([*main] [*process]) col([*chart] [*web$A_PORT]))"
ok "...a page moved to the new stack is not reloaded" "$A_LOADED" 1 eval --frame "$(frame 1 $A_PORT)" 'loadedAt + " " + document.getElementById("field").value'

drag 1 "$(xy 1 "$(tab "$PAGE_A")")" "$(xy 1 "$(body process)" 0.5 0.995)"
shape "a tab dropped at a stack's very edge docks beside the split around it" 1 "col(row([*terminal,files,readme] col([*main] [*process]) [*chart]) [*web$A_PORT])"
ok "...the page still not reloaded" "$A_LOADED" 1 eval --frame "$(frame 1 $A_PORT)" 'loadedAt + " " + document.getElementById("field").value'

drag 1 "$(xy 1 "$(tab "$PAGE_A")")" "$(xy 1 "$(body main)")"
shape "a lone tab dropped on another stack leaves no stack behind" 1 "row([*terminal,files,readme] col([main,*web$A_PORT] [*process]) [*chart])"
ok "...the page, whose stack went, not reloaded" "$A_LOADED" 1 eval --frame "$(frame 1 $A_PORT)" 'loadedAt + " " + document.getElementById("field").value'

SPLITTER='.wk-dock-layout > .wk-dock-split > .wk-dock-splitter'
before=$(on 1 eval "document.querySelector('.wk-dock-layout > .wk-dock-split > .wk-dock-stack').style.flex")
p=$(xy 1 "$SPLITTER")
drag 1 "$p" "$(( ${p%,*} + 60 )),${p#*,}"
after=$(on 1 eval "document.querySelector('.wk-dock-layout > .wk-dock-split > .wk-dock-stack').style.flex")
report "a splitter dragged resizes its neighbours" "$([[ $before != "$after" && -n $after ]] && echo 1)" "$before -> $after" "a new flex"

on 1 click "$(tab terminal)" >/dev/null
on 1 click ".wk-dock-stack:has($(tab terminal).active) .wk-dock-toolbar button" >/dev/null
until_ok "a panel's toolbar works on its panel: the terminal counts" "count\\n6" 1 eval "document.querySelector('$(body terminal) > .wk-dock-content:not([hidden])').textContent"

# --- a page of the app's own origin, in the other window
on $W2 click "$(tab "$PAGE_C")" >/dev/null
until_ok "a page of the app's origin loads in its panel" "web.local/frame.html" $W2 frames
ok "...and reaches its window's chrome.vista, through top" '"function"' $W2 eval --frame "$(frame $W2 web.local)" 'typeof top.chrome.vista.open'
on $W2 eval --frame "$(frame $W2 web.local)" 'document.getElementById("field").value = "same"' >/dev/null
C_LOADED=$(page $W2 web.local)
on $W2 click "$(tab console)" >/dev/null
on $W2 click "$(tab "$PAGE_C")" >/dev/null
shape "...shown again" $W2 "col([outline,*web$B_PORT] [console,preview,*webLocal])"
ok "...not reloaded by a tab switch" "$C_LOADED" $W2 eval --frame "$(frame $W2 web.local)" 'loadedAt + " " + document.getElementById("field").value'
drag $W2 "$(xy $W2 "$(tab "$PAGE_C")")" "$(xy $W2 "$(body outline)")"
shape "...moved to another stack" $W2 "col([outline,web$B_PORT,*webLocal] [*console,preview])"
ok "...nor by the move" "$C_LOADED" $W2 eval --frame "$(frame $W2 web.local)" 'loadedAt + " " + document.getElementById("field").value'

# --- between windows
drag 1 "$(xy 1 "$(tab terminal)")" "$(xy_from 1 $W2 "$(body console)")"
shape "a tab dragged into another window docks there" $W2 "col([outline,web$B_PORT,*webLocal] [console,preview,*terminal])"
shape "...and leaves the window it came from" 1 "row([*files,readme] col([main,*web$A_PORT] [*process]) [*chart])"
ok "...with what its panel keeps: the count" "count\\n6" $W2 eval "document.querySelector('$(body terminal) > .wk-dock-content:not([hidden])').textContent"

before=$(others)
p=$(on 1 eval '[innerWidth, screen.availHeight * 0.85 + screen.availTop - screenY].map(Math.round).join(",")' | tr -d '"')
drag 1 "$(xy 1 "$(tab chart)")" "$(( ${p%,*} / 3 )),${p#*,}"
W3=
for i in $(seq 30); do
  W3=$(comm -13 <(sort <<<"$before") <(others | sort) | head -1)
  [[ -n $W3 ]] && break
  sleep 0.1
done
report "a tab dropped on the desktop opens a window of its own" "$([[ -n $W3 ]] && echo 1)" "$("${V[@]}" windows)" "a window besides 1 and $W2"
if [[ -n $W3 ]]; then
  shape "...holding just that panel" "$W3" "[*chart]"
  until_ok "...all of it on screen, though dropped near the screen's bottom" true "$W3" eval "$ON_SCREEN"
  shape "...gone from the window it came from" 1 "row([*files,readme] col([main,*web$A_PORT] [*process]))"
  drag "$W3" "$(xy "$W3" "$(tab chart)")" "$(xy_from "$W3" 1 "$(body files)")"
  shape "a torn-off panel dragged back docks there" 1 "row([files,readme,*chart] col([main,*web$A_PORT] [*process]))"
  for i in $(seq 30); do others | grep -qx "$W3" || break; sleep 0.1; done
  report "...and its window, left empty, closes" "$(others | grep -qx "$W3" || echo 1)" "$("${V[@]}" windows)" "no window $W3"
fi

# across the other window, then out past it - most likely onto another application, which may claim
# the drop: the tab tears off all the same, no layout having docked it. On a failure, what the drag
# ended with: where, its drop effect, and the source window's left and width
before=$(others)
p=$(on $W2 eval '[screenX + outerWidth + 40, screenY + outerHeight / 2].map(Math.round).join(",")' | tr -d '"')
o=$(on 1 eval '[screenX, screenY].join(",")' | tr -d '"')
on 1 eval 'window.__end = null; document.addEventListener("dragend", e => window.__end = [e.screenX, e.screenY, e.dataTransfer.dropEffect, screenX, outerWidth].join(" "), {capture: true, once: true})' >/dev/null
drag 1 "$(xy 1 "$(tab chart)")" "$(( ${p%,*} - ${o%,*} )),$(( ${p#*,} - ${o#*,} ))"
W4=
for i in $(seq 30); do
  W4=$(comm -13 <(sort <<<"$before") <(others | sort) | head -1)
  [[ -n $W4 ]] && break
  sleep 0.1
done
report "a tab dragged across another window and dropped past it opens a window of its own" "$([[ -n $W4 ]] && echo 1)" \
  "$("${V[@]}" windows; on 1 eval 'window.__end')" "a window besides 1 and $W2"
if [[ -n $W4 ]]; then
  shape "...holding just that panel" "$W4" "[*chart]"
  until_ok "...all of it on screen, though dropped near the screen's right edge" true "$W4" eval "$ON_SCREEN"
  drag "$W4" "$(xy "$W4" "$(tab chart)")" "$(xy_from "$W4" 1 "$(body files)")"
  shape "...which docks back" 1 "row([files,readme,*chart] col([main,*web$A_PORT] [*process]))"
  for i in $(seq 30); do others | grep -qx "$W4" || break; sleep 0.1; done
fi

# --- closing
on 1 click "$(tab process) .close" >/dev/null
shape "a stack's last tab closed takes its stack along" 1 "row([files,readme,*chart] [main,*web$A_PORT])"
on 1 eval "document.querySelector('$(tab files)').dispatchEvent(new MouseEvent('auxclick', {button: 1, bubbles: true}))" >/dev/null
shape "a middle click closes a tab" 1 "row([readme,*chart] [main,*web$A_PORT])"
on $W2 eval 'chrome.vista.requestClose()' >/dev/null
for i in $(seq 30); do others | grep -qx "$W2" || break; sleep 0.1; done
report "closing the other window" "$(others | grep -qx "$W2" || echo 1)" "$("${V[@]}" windows)" "no window $W2"
shape "...hands its panels to the main window" 1 "row([readme,chart,outline,web$B_PORT,webLocal,console,preview,*terminal] [main,*web$A_PORT])"

# --- after a restart
LAST=$(on 1 eval "$SHAPE")
"${V[@]}" quit >/dev/null
wait "$APP" 2>/dev/null
start
ok "after a restart" found 1 wait --timeout 20000 --selector "$(tab "$PAGE_A")"
until_ok "...the workspace is as it was" "$LAST" 1 eval "$SHAPE"
for i in $(seq 20); do [[ -z $(others) ]] || break; sleep 0.1; done
report "...in one window" "$([[ -z $(others) ]] && echo 1)" "$("${V[@]}" windows)" "the main window alone"

printf '%d passed, %d failed\n' "$passed" "$failed"
[[ $failed == 0 ]]
