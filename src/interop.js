function interop(opts) {
    // WebView2 runs this in every frame, but an iframe's messages go to its own frame, not to the window,
    // and the metrics host object is the top frame's: a chrome.vista there would do nothing (and asking
    // for metrics there rejects, uncaught). Same-origin frames can reach window.top.chrome.vista
    if (window !== window.top) return;
    const {webview} = window.chrome;
    const {metrics} = webview.hostObjects;
    const placementListeners = new Set();
    let closeHandler = null;
    // takeDragImage() calls waiting for the screen to be taken, in order, and showDragImage()'s listener
    const taking = [];
    let awayListener = null;

    // what the window sends the page: where it is, and that it is asked to close
    webview.addEventListener("message", ({data}) => {
        if (data?.type === "placement") {
            vista.placement = data.payload;
            placementListeners.forEach(listener => listener(data.payload));
        } else if (data?.type === "closing") {
            closeHandler?.();
        } else if (data?.type === "dragImageTaken") {
            taking.shift()?.();
        } else if (data?.type === "dragImageAway") {
            awayListener?.(!!data.payload?.away);
        }
    });

    const vista = window.chrome.vista = {
        webRoot: opts.webRoot,
        // what open() handed this window, null for one the native app opened
        state: opts.state,
        // {x, y, width, height, maximized}: the normal rect in physical pixels; null until the window reports it
        placement: null,
        getProcessInfos() {
            return new Promise(resolve => metrics.getProcessInfos(json => resolve(JSON.parse(json))));
        },
        // a dragged tab past the window. showDragImage(away) as the drag starts: `away(true)` as the
        // cursor leaves the window, `away(false)` as it comes back. takeDragImage() then - the first time
        // it is away - takes what is on the screen in `rect` - a DOMRect or {x, y, width, height} in CSS
        // px of the viewport - `scale` times its size, the pointer at `atX`, `atY` in it, cut to `shapes`
        // ([{x, y, width, height, radius}] in CSS px of the rect; none for all of it), resolving once
        // taken: what is there may move then. It shows solid, following the cursor while it is off this
        // window, until hideDragImage() or the button's release
        takeDragImage(rect, scale = 1, atX = 0, atY = 0, shapes = []) {
            const {x = 0, y = 0, width = 0, height = 0} = rect ?? {};
            return new Promise(resolve => {
                taking.push(resolve);
                webview.postMessage({type: "takeDragImage", payload: {x, y, width, height, scale, atX, atY, shapes}});
            });
        },
        showDragImage(away) {
            awayListener = typeof away === "function" ? away : null;
            webview.postMessage({type: "showDragImage"});
        },
        hideDragImage() {
            awayListener = null;
            webview.postMessage({type: "hideDragImage"});
        },
        dragStart(e) {
            webview.postMessage({type: "dragstart", payload: {startX: e.screenX, startY: e.screenY}});
        },
        dragEnd(e) {
            webview.postMessage({type: "dragend", payload: {endX: e.screenX, endY: e.screenY}});
        },
        drag(e) {
            webview.postMessage({type: "drag", payload: {x: e.screenX, y: e.screenY}});
        },
        minimize() {
            webview.postMessage({type: "minimize"});
        },
        maximize() {
            webview.postMessage({type: "maximize"});
        },
        restore() {
            webview.postMessage({type: "restore"});
        },
        snap() {
            webview.postMessage({type: "snap"});
        },
        // closes the flyout snap() opened once the pointer is off it and off `button` - what opened it, a
        // DOMRect or {x, y, width, height} in CSS px of the viewport - as when a maximize button is left
        unsnap(button) {
            const {x = 0, y = 0, width = 0, height = 0} = button ?? {};
            webview.postMessage({type: "unsnap", payload: {x, y, width, height}});
        },
        // closes the window, without asking onClose's handler - what the handler itself calls
        close() {
            webview.postMessage({type: "close"});
        },
        // closes the window as its system close button would: onClose's handler is asked first
        requestClose() {
            webview.postMessage({type: "requestClose"});
        },
        // closes every window
        quit() {
            webview.postMessage({type: "quit"});
        },
        // another window at the cursor: {url?, state?, width?, height?, placement?}, sizes in CSS pixels
        open(options = {}) {
            webview.postMessage({type: "open", payload: options});
        },
        // called whenever the window is moved, resized, maximized or restored; returns an unsubscribe
        onPlacement(listener) {
            placementListeners.add(listener);
            return () => placementListeners.delete(listener);
        },
        setPlacement(placement) {
            webview.postMessage({type: "setPlacement", payload: placement});
        },
        // from now on, closing the window - its X, Alt+F4, the taskbar - calls `handler` instead, which
        // closes it with close() or quit(); a handler that takes over 3 s is overruled
        onClose(handler) {
            closeHandler = handler;
            webview.postMessage({type: "handlesClose"});
        }
    };

    webview.postMessage({type: "placement"});
}
