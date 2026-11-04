#!/usr/bin/env bash
# test/repl/run.sh [bin dir] - the REPL's tests: starts test_main on test/repl/index.html with the REPL
# (pipe vista-repl-test) and checks each command through vistactl. Git Bash on Windows; build first.
#   test/repl/run.sh                     # build/bin/Debug
#   test/repl/run.sh build/bin/Release
# Prints each failure, and a count; exits 1 on any failure.
set -u
cd "$(dirname "$0")/../.."
BIN=$(realpath "${1:-build/bin/Debug}")
ROOT=$(cygpath -w "$PWD/test/repl")
TMP=$(mktemp -d)
WTMP=$(cygpath -w "$TMP")
V=("$BIN/vistactl.exe" -n repl-test)

"$BIN/test_main.exe" --repl=repl-test "$ROOT" index.html >"$TMP/app.log" 2>&1 &
APP=$!
SERVERS=()
cleanup() {
  "${V[@]}" --wait 1 quit >/dev/null 2>&1
  wait "$APP" 2>/dev/null
  for s in "${SERVERS[@]}"; do kill "$s" 2>/dev/null; done
  rm -rf "$TMP"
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
# ok <name> <expected substring> <vistactl args...>: succeeds, printing that. Run in $CWD if set
ok() {
  local name=$1 expected=$2
  shift 2
  local out
  out=$(cd "${CWD:-.}" && "${V[@]}" "$@" 2>&1)
  local status=$?
  report "$name" "$([[ $status == 0 && $out == *"$expected"* ]] && echo 1)" "$out" "$expected"
}
# fails <name> <expected substring> <vistactl args...>: fails, saying that
fails() {
  local name=$1 expected=$2
  shift 2
  local out
  out=$("${V[@]}" "$@" 2>&1)
  local status=$?
  report "$name" "$([[ $status != 0 && $out == *"$expected"* ]] && echo 1)" "$out" "(an error) $expected"
}
# js <name> <expected substring> <expression>: what the page says
js() { ok "$1" "$2" eval "$3"; }
# the uid the last snapshot gave a node: uid <role> <name>
uid() { "${V[@]}" snapshot | grep -m1 "$1 \"$2\"" | sed -E 's/.*\[([0-9]+)\].*/\1/'; }

# --- start
ok "the page loads" found wait --timeout 20000 --selector '#count'
ok "windows" '"REPL test"' windows
js "chrome.vista in the top frame only" '"object undefined"' 'typeof chrome.vista + " " + typeof document.querySelector("iframe").contentWindow.chrome.vista'
report "no uncaught exception on load" "$("${V[@]}" console | grep -q Uncaught || echo 1)" "$("${V[@]}" console)" "no Uncaught"

# --- eval
js "eval" 2 '1 + 1'
js "eval awaits" '"done"' 'await new Promise(r => setTimeout(() => r("done"), 50))'
js "eval returns objects" '"fruit": "pear"' 'await (await fetch("data.json")).json()'
fails "eval reports exceptions" "boom" eval 'throw new Error("boom")'
ok "eval --on an element" '"count"' eval --on '#count' 'el => el.textContent'

# --- snapshot and input
ok "snapshot" 'button "count"' snapshot
ok "snapshot nests the iframe" 'button "inner"' snapshot
ok "click by selector" clicked click '#count'
js "the click reached the page" '"clicked 1"' 'out.textContent'
ok "click by uid" clicked click "$(uid button count)"
js "...and reached the page" '"clicked 2"' 'out.textContent'
ok "click in the iframe" clicked click "$(uid button inner)"
js "...reached the iframe" '"inner clicked"' 'document.querySelector("iframe").contentDocument.querySelector("#inner").textContent'
ok "fill" filled fill '#name' 'Ann "Lee"'
js "...the field" '"Ann \"Lee\""' 'document.querySelector("#name").value'
ok "type" typed type '!'
ok "press a shortcut" pressed press Control+A
ok "press a key" pressed press Backspace
js "...the keys reached the field" '""' 'document.querySelector("#name").value'
ok "fill a select" "selected pear" fill '#fruit' pear
js "...the select" '"fruit: pear"' 'out.textContent'
ok "fill a checkbox" checked fill '#agree' true
js "...the page saw it" '"agree: true"' 'out.textContent'
ok "fill a checkbox off" unchecked fill '#agree' off
fails "fill a checkbox, not a boolean" "takes true or false" fill '#agree' maybe
ok "form" "#name: filled" form '#name' Bea '#fruit' apple '#agree' yes '#large' true
js "...every field" '"Bea apple true true"' '["#name", "#fruit", "#agree", "#large"].map(s => document.querySelector(s)).map(e => e.type === "checkbox" || e.type === "radio" ? e.checked : e.value).join(" ")'
fails "form, a value missing" "usage: form" form '#name'
ok "focus the ime field" filled fill '#ime' ''
ok "ime <text>" "composing" ime にほん
js "...composing in the field" '"にほん"' 'document.querySelector("#ime").value'
ok "ime commit <text>" committed ime commit 日本
js "...the composition events" '"start,update にほん,update 日本,end 日本"' 'compositions.join(",")'
js "...the field" '"日本"' 'document.querySelector("#ime").value'
"${V[@]}" eval 'compositions.length = 0' >/dev/null
"${V[@]}" ime abc >/dev/null
ok "ime cancel" cancelled ime cancel
js "...the field is unchanged" '"日本"' 'document.querySelector("#ime").value'
fails "ime commit with nothing composed" "nothing is being composed" ime commit
saved=$("${V[@]}" clipboard 2>/dev/null)
ok "clipboard set" set clipboard set 'from the REPL'
ok "clipboard" 'from the REPL' clipboard
"${V[@]}" fill '#name' '' >/dev/null
ok "...pasted with Control+V" pressed press Control+V
js "...into the field" '"from the REPL"' 'document.querySelector("#name").value'
"${V[@]}" press Control+A >/dev/null
"${V[@]}" eval 'document.querySelector("#name").value = "copied"; document.querySelector("#name").select(); 1' >/dev/null
"${V[@]}" press Control+C >/dev/null
ok "...copied with Control+C" copied clipboard
"${V[@]}" clipboard set "$saved" >/dev/null  # the user's, as it was
ok "hover" hovering hover '#pad'
js "...the page saw the pointer" '"hovered"' 'out.textContent'
ok "drag" dragged drag '#pad' 150,60
js "...moves with a button down" true 'moves > 0'
ok "scroll" scrolled scroll '#scroller' 100
js "...the element scrolled" true 'document.querySelector("#scroller").scrollTop > 0'
printf 'abc' >"$TMP/a.txt"
CWD=$TMP ok "upload, a path relative to vistactl's directory" "1 file set" upload '#file' a.txt
js "...the page got the file" '"files: a.txt:3"' 'out.textContent'
fails "upload a missing file" "no file" upload '#file' "$TMP/nosuch.txt"

# --- waiting
ok "wait for text" found wait REPL test
fails "wait for missing text times out" "not found" wait --timeout 300 no such text
"${V[@]}" click '#later' >/dev/null
ok "wait --selector" found wait --selector '#late'
ok "wait --gone --selector" gone wait --gone --selector '#nosuch'
fails "wait --selector, a bad one" "not a valid selector" wait --selector 'div['
ok "wait --js" found wait --js 'clicks >= 2'
fails "wait --js reports the last error" "nosuch is not defined" wait --timeout 300 --js 'nosuch.x'
"${V[@]}" click '#fetch' >/dev/null
ok "wait --idle" idle wait --idle
js "...after the fetch" '"fetched"' 'out.textContent'

# --- dialogs
ok "a click opening a dialog succeeds" "opened a confirm" click '#confirm'
ok "dialog shows it" 'confirm "sure?"' dialog
fails "commands fail while it's open" "blocked on a confirm" eval 1
ok "dialog dismiss" dismissed dialog dismiss
js "...the page got false" '"confirm: false"' 'out.textContent'
"${V[@]}" click '#prompt' >/dev/null
ok "dialog accept, a prompt's default" accepted dialog accept
js "...the page got the default" '"prompt: bob"' 'out.textContent'
"${V[@]}" click '#prompt' >/dev/null
ok "dialog accept <text>" accepted dialog accept Ann
js "...the page got the text" '"prompt: Ann"' 'out.textContent'
fails "dialog with none open" "no dialog is open" dialog accept

# --- logs
ok "console" "ready {page: \"test\"}" console
"${V[@]}" eval 'setTimeout(() => { throw new Error("late boom") }); 1' >/dev/null
"${V[@]}" sleep 200 >/dev/null
ok "console shows exceptions" "late boom" console
ok "...on a line each" "(... console #" console
"${V[@]}" eval 'nested(); 1' >/dev/null
"${V[@]}" sleep 200 >/dev/null
n=$("${V[@]}" console | grep -m1 '\[error\] deep' | sed -E 's/^#([0-9]+).*/\1/')
ok "console <#n>: the stack" "at later (https://web.local/index.html" console "#$n"
ok "...its async part" "-- setTimeout --" console "$n"
ok "...its objects, whole" '"b": "c"' console "$n"
fails "console <#n>, no such message" "no message #99999" console 99999
ok "network" "data.json" network --filter data.json
n=$("${V[@]}" network --filter data.json | head -1 | sed -E 's/^#([0-9]+).*/\1/')
ok "request, with its body" '"fruit": "pear"' request "$n"

# --- screenshots
ok "screenshot" "$WTMP" screenshot "$TMP/page.png"
report "...is a PNG" "$([[ $(head -c 4 "$TMP/page.png" | tail -c 3) == PNG ]] && echo 1)" "$(head -c 8 "$TMP/page.png" | od -c | head -1)" PNG
ok "screenshot --on" "$WTMP" screenshot --on '#pad' "$TMP/pad.png"
ok "screenshot --screen" "screen px" screenshot --screen "$TMP/screen.png"

# --- emulation
ok "emulate media" "prefers-color-scheme: dark" emulate media dark
js "...matchMedia" true 'matchMedia("(prefers-color-scheme: dark)").matches'
ok "emulate timezone" "Asia/Tokyo" emulate timezone Asia/Tokyo
js "...Intl" '"Asia/Tokyo"' 'Intl.DateTimeFormat().resolvedOptions().timeZone'
ok "emulate viewport" "390x844" emulate viewport 390x844
js "...innerWidth" 390 'innerWidth'
ok "emulate permission" "notifications denied" emulate permission notifications denied
js "...Notification.permission" '"denied"' 'Notification.permission'
ok "emulate reset" "no emulation" emulate reset
js "...all off" '"light default"' '(matchMedia("(prefers-color-scheme: dark)").matches ? "dark " : "light ") + Notification.permission'
fails "emulate a bad preset" "no network preset" emulate network bogus

# --- events and traces
ok "events listen" "listening to Animation.animationStarted" events listen Animation.animationStarted
"${V[@]}" cdp Animation.enable >/dev/null
"${V[@]}" eval 'document.querySelector("#pad").animate([{opacity: 0}, {opacity: 1}], 300); 1' >/dev/null
"${V[@]}" sleep 200 >/dev/null
ok "events" "Animation.animationStarted" events
ok "events stop" stopped events stop
ok "trace start" tracing trace start
"${V[@]}" click '#busy' >/dev/null
ok "trace stop lists the long task" " ms at " trace stop "$TMP/trace.json"
report "...the trace file" "$([[ -s $TMP/trace.json ]] && echo 1)" "$(ls -la "$TMP")" trace.json

# --- downloads
mkdir -p "$TMP/dl"
ok "downloads to" "downloads go to" downloads to "$TMP/dl"
"${V[@]}" click '#download' >/dev/null
ok "downloads wait" completed downloads wait
"${V[@]}" click '#download' >/dev/null
ok "a second download, unprompted" "data (1).json" downloads wait
report "...the files" "$([[ -s $TMP/dl/data.json && -s "$TMP/dl/data (1).json" ]] && echo 1)" "$(ls "$TMP/dl")" "data.json, data (1).json"
fails "downloads wait, with none new" "no download started" downloads wait --timeout 300
ok "downloads to default" "where WebView2 puts them" downloads to default

# --- the native window
ok "window" "dpi" window
"${V[@]}" eval 'chrome.vista.onPlacement(p => window.placed = p); 1' >/dev/null
ok "window move" "normal 200,150" window move 200 150
js "...the page got the placement" '"200,150"' 'placed.x + "," + placed.y'
ok "window maximize" maximized window maximize
ok "window restore" normal window restore
ok "window monitors" "work area" window monitors
fails "window place, off every monitor" "no monitor" window place 99999 99999 800 600
ok "resize" "640x480" resize 640 480

# --- navigation
ok "navigate" "frame.html" navigate https://web.local/frame.html
ok "back" "index.html" back
ok "forward" "frame.html" forward
ok "reload" "frame.html" reload
"${V[@]}" back >/dev/null

# --- windows
ok "open" "window 2" open https://web.local/frame.html --width 500 --height 300
ok "...selected" "* 2" windows
ok "select" "* 1" select 1
ok "@N targets a window" '"frame"' @2 eval 'document.title'
ok "close" "closing window 2" @2 close
"${V[@]}" sleep 500 >/dev/null
fails "...it's gone" "no window 2" @2 eval 1

# --- cross-origin frames: test/repl served on two ports, so that cross.html's frames are cross-origin -
# one same-site, in the page's process, the other cross-site, in a process of its own. Needs Python
PY=$(command -v python || command -v python3)
if [[ -n $PY ]] && command -v curl >/dev/null; then
  for port in 18431 18432; do
    "$PY" -m http.server $port --bind 127.0.0.1 --directory "$ROOT" >/dev/null 2>&1 &
    SERVERS+=($!)
  done
  for _ in $(seq 50); do
    curl -s -o /dev/null http://127.0.0.1:18432/frame.html && curl -s -o /dev/null http://127.0.0.1:18431/frame.html && break
    sleep 0.1
  done
  ok "a page with cross-origin frames" "cross.html" navigate 'http://127.0.0.1:18431/cross.html?port=18432'
  "${V[@]}" sleep 300 >/dev/null
  ok "frames" "3 https://web.local/frame.html  cross-origin, in a process of its own" frames
  ok "...the same-site one" "2 http://127.0.0.1:18432/frame.html  cross-origin" frames
  snap=$("${V[@]}" snapshot)
  report "snapshot nests both" "$([[ $(grep -c 'button "inner"' <<<"$snap") == 2 ]] && echo 1)" "$snap" 'button "inner" twice'
  same=$(grep 'button "inner"' <<<"$snap" | head -1 | sed -E 's/.*\[([0-9]+)\].*/\1/')
  cross=$(grep 'button "inner"' <<<"$snap" | tail -1 | sed -E 's/.*\[([0-9]+)\].*/\1/')
  crossField=$(grep 'textbox "field"' <<<"$snap" | tail -1 | sed -E 's/.*\[([0-9]+)\].*/\1/')
  ok "click in the same-site frame" clicked click "$same"
  ok "...eval --frame <n>" '"inner clicked"' eval --frame 2 'document.querySelector("#inner").textContent'
  ok "click in the out-of-process frame" clicked click "$cross"
  ok "...eval --frame <url part>" '"inner clicked"' eval --frame web.local 'document.querySelector("#inner").textContent'
  ok "...its console message" "inner click from https://web.local" console
  ok "fill in the out-of-process frame" filled fill "$crossField" 'far away'
  ok "...the field" '"far away"' eval --frame 3 'document.querySelector("#field").value'
  ok "eval --on an element there" '"field"' eval --on "$crossField" 'el => el.id'
  ok "screenshot --on an element there" "$WTMP" screenshot --on "$cross" "$TMP/cross.png"
  ok "wait --frame --js" found wait --frame 3 --js 'document.querySelector("#field").value === "far away"'
  ok "a dialog there" "opened a confirm" eval --frame 3 'confirm("from afar")'
  ok "...answered there" accepted dialog accept
  ok "...unblocked" 2 eval 1+1
  fails "eval --frame, no such frame" "no frame 9" eval --frame 9 1
  "${V[@]}" back >/dev/null
else
  echo "(cross-origin frames skipped: no python or curl)"
fi

# --- the rest
ok "cdp" '"result"' cdp Runtime.evaluate '{"expression": "6 * 7"}'
fails "an unknown command" "unknown command" frobnicate
ok "interactive mode" '"x y"' <<<'eval ["x", "y"].join(" ")'
ok "quit" "closing every window" quit
wait "$APP" 2>/dev/null
report "the app exits" "$(kill -0 "$APP" 2>/dev/null || echo 1)" "still running" "exited"

echo "$passed passed, $failed failed"
[[ $failed == 0 ]]
