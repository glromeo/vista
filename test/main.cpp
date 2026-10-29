#include "webview.h"
#include "logger.h"
#include <windows.h>
#include <iostream>


int main()
{
    // Set log level (default is INFO)
    // logger.setLevel(LogLevel::DEBUG);  // Uncomment to see debug messages
    logger.setLevel(LogLevel::TRACE); // See all messages

    logger.info("Vista WebView2 application starting...");

    // The wizkit vista-dock example's release build (`npm run build` in wizkit/examples/vista-dock);
    // its tabs tear off into windows of their own, opened from JS. For distribution, apps will set
    // their own webRoot
    auto view = new WebView({
        .x = 100,
        .y = 100,
        .webRoot = L"D:/Workspace/wizkit/examples/vista-dock/build"
    });

    logger.info("Navigating to: https://web.local/index.html");
    view->navigateTo(L"https://web.local/index.html");

    // A second window to drag panels to and from. Its panels must not share ids with the first
    // window's, so it starts from a layout of its own, as a torn-off window would - and like one,
    // it closes once its last panel leaves
    auto view2 = new WebView({
        .x = 1100,
        .y = 100,
        .webRoot = L"D:/Workspace/wizkit/examples/vista-dock/build",
        .state = LR"({"layout": {"kind": "split", "id": "split-100", "direction": "column", "sizes": [1, 1], "children": [
            {"kind": "stack", "id": "stack-101", "active": "outline", "panels": [
                {"id": "outline", "title": "Outline", "icon": "menu-2"}, {"id": "bookmarks", "title": "Bookmarks", "icon": "bookmark"}]},
            {"kind": "stack", "id": "stack-102", "active": "console", "panels": [
                {"id": "console", "title": "Console"}, {"id": "preview", "title": "Preview", "icon": "eye"}]}
        ]}})"
    });

    logger.info("Navigating to: https://web.local/index.html");
    view2->navigateTo(L"https://web.local/index.html");

    // the main window, and every window opened from it
    WebView::joinAll();
    logger.info("Application shutting down");
    return 0;
}
