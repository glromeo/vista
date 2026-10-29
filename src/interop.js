function interop(opts) {
    const {webview} = window.chrome;
    const {metrics} = webview.hostObjects;
    window.chrome.vista = {
        webRoot: opts.webRoot,
        // what open() handed this window, null for one the native app opened
        state: opts.state,
        getProcessInfos() {
            return new Promise(resolve => metrics.getProcessInfos(json => resolve(JSON.parse(json))));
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
        close() {
            webview.postMessage({type: "close"});
        },
        // another window at the cursor: {url?, state?, width?, height?}, sizes in CSS pixels
        open(options = {}) {
            webview.postMessage({type: "open", payload: options});
        }
    };
}
