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

    // The wizkit vista-dock example's release build (`npm run build` in wizkit/packages/desktop/vista).
    // The page restores the workspace it saved, opening its other windows from JS; on a first run it
    // opens a second window of its own. For distribution, apps will set their own webRoot
    auto view = new WebView({
        .x = 100,
        .y = 100,
        .webRoot = L"D:/Workspace/wizkit/packages/desktop/vista/build"
    });

    logger.info("Navigating to: https://web.local/index.html");
    view->navigateTo(L"https://web.local/index.html");

    // the main window, and every window opened from it
    WebView::joinAll();
    logger.info("Application shutting down");
    return 0;
}
