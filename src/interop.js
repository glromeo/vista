function interop(opts) {
    // WebView2 runs this in every frame, but an iframe's messages go to its own frame, not to the window,
    // and the metrics host object is the top frame's: a chrome.vista there would do nothing (and asking
    // for metrics there rejects, uncaught). Same-origin frames can reach window.top.chrome.vista
    if (window !== window.top) return;
    const {webview} = window.chrome;
    // Popups drawn past the window, in this page's own DOM: window.open("about:blank", popups.prefix + name,
    // "popup") gives a frameless, transparent window that never takes the activation, whose document is this
    // page's to fill - same origin, same process - hidden until placed. place(name, {x, y, width, height}) shows
    // it there, in CSS px of the viewport, past the window's edges if need be; place(name, null) hides it.
    // A popup goes over those shown before it as it shows; moved after that, it keeps its place among
    // them unless rect.raise brings it over them again - a float pressed, over the other floats.
    // popup.close() lets it go; reloading the page lets them all go
    const popups = {
        prefix: "vista-popup:",
        place(name, rect) {
            const payload = {name};
            if (rect) Object.assign(payload, {x: rect.x, y: rect.y, width: rect.width, height: rect.height, bleed: rect.bleed ?? 0, raise: !!rect.raise});
            webview.postMessage({type: "popupPlace", payload});
        },
        // the keyboard to that popup - a field in it clicked - or, with null, back to this page
        focus(name) {
            webview.postMessage({type: "popupFocus", payload: {name: name ?? null}});
        }
    };
    // a panel's page - shown in a dock panel of a window, not in a window of its own - has only its id:
    // the window it is in moves it, and follows its title and focus
    if (opts.panel) {
        window.chrome.vista = {webRoot: opts.webRoot, panel: opts.panel, id: opts.id, popups};
        return;
    }
    const {metrics} = webview.hostObjects;
    const placementListeners = new Set();
    let closeHandler = null;
    // takeDragImage() calls waiting for the screen to be taken, in order, and showDragImage()'s listener
    const taking = [];
    let awayListener = null;
    // what the window says about its panels, and about another window dragged over it
    const listeners = {panelSnapshot: new Set(), panelFocus: new Set(), panelTitle: new Set(), windowDrag: new Set(), windowDrop: new Set()};
    const listen = (type, listener) => {
        listeners[type].add(listener);
        return () => listeners[type].delete(listener);
    };

    // what the window sends the page: where it is, and that it is asked to close
    webview.addEventListener("message", ({data}) => {
        if (data?.type in listeners) {
            listeners[data.type].forEach(listener => listener(data.payload ?? null));
        } else if (data?.type === "placement") {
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
        // this window's number, as the windows' messages about each other name it
        id: opts.id,
        // pages shown in this window's dock panels, each a view of its own laid over the place the page
        // keeps for it - and moved, live, to the window that mounts it next
        views: {
            // shows the panel `id` here: the one already open - in another window, say - as it is, or a
            // new one on `url`
            mount(id, url) {
                webview.postMessage({type: "panelMount", payload: {id, url}});
            },
            // [{id, x, y, width, height, visible}]: where this page keeps them, in CSS px of the viewport
            place(places) {
                webview.postMessage({type: "panelPlace", payload: {places}});
            },
            // no longer here: it waits for a window to mount it, and closes if none does soon
            release(id) {
                webview.postMessage({type: "panelRelease", payload: {id}});
            },
            // closes it - its tab was closed
            destroy(id) {
                webview.postMessage({type: "panelDestroy", payload: {id}});
            },
            // [{x, y, width, height}]: what this page draws over its panels, cut out of them
            occlude(rects) {
                webview.postMessage({type: "panelOcclude", payload: {rects}});
            },
            // listener({id, png}): while a drag is over the window its panels are hidden, so what the page
            // draws over them shows; it shows `png` (base64) in each one's place meanwhile, "" once it is back
            onSnapshot: listener => listen("panelSnapshot", listener),
            // listener({id}): a panel took the focus
            onFocus: listener => listen("panelFocus", listener),
            // listener({id, title}): a panel's page changed its title
            onTitle: listener => listen("panelTitle", listener)
        },
        // whether moving this window by its title bar over another docks it there, as a torn-off tab's does
        setDockable(dockable) {
            webview.postMessage({type: "dockable", payload: {dockable: !!dockable}});
        },
        // listener({source, x, y} or null): a dockable window - `source` - is dragged over this one, the
        // cursor at x, y in CSS px of the viewport; null as it leaves
        onWindowDrag: listener => listen("windowDrag", listener),
        // listener({source, x, y}): and let go there
        onWindowDrop: listener => listen("windowDrop", listener),
        popups,
        // what open() handed this window, null for one the native app opened
        state: opts.state,
        // {x, y, width, height, maximized}: the normal rect in physical pixels; null until the window reports it
        placement: null,
        getProcessInfos() {
            return new Promise(resolve => metrics.getProcessInfos(json => resolve(JSON.parse(json))));
        },
        // a dragged tab where the page can't draw it. showDragImage(away) as the drag starts: `away(true)`
        // as the picture takes over from the page's tab - the cursor off the window, or the picture past
        // its edge - `away(false)` as the page's does again. takeDragImage(rect, atX, atY, radius) takes
        // the picture: what is on the screen in `rect` - a DOMRect or {x, y, width, height} in CSS px of
        // the viewport - the cursor at `atX`, `atY` on it, its corners rounded by `radius`; it resolves
        // once taken, when what is there may move. hideDragImage() as the drag ends
        showDragImage(away) {
            awayListener = typeof away === "function" ? away : null;
            webview.postMessage({type: "showDragImage"});
        },
        takeDragImage(rect, atX = 0, atY = 0, radius = 0) {
            const {x = 0, y = 0, width = 0, height = 0} = rect ?? {};
            return new Promise(resolve => {
                taking.push(resolve);
                webview.postMessage({type: "takeDragImage", payload: {x, y, width, height, atX, atY, radius}});
            });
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
