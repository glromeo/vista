#include "webview.h"
#include "logger.h"
#include <windows.h>
#include <iostream>
#include <string>


// test_main [webRoot [page]] - e.g. `test_main web unbounded.html` for the unbounded-element probe
int wmain(int argc, wchar_t** argv)
{
    // Set log level (default is INFO)
    // logger.setLevel(LogLevel::DEBUG);  // Uncomment to see debug messages
    logger.setLevel(LogLevel::TRACE); // See all messages

    logger.info("Vista WebView2 application starting...");

    // Unbounded elements (el.showUnboundedElement()): elements drawn in a popup surface of their own,
    // past the window's bounds. The --enable-blink-features switches don't expose the API; this does
    WebView::setBrowserArguments(L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb");

    // The wizkit vista-dock example's release build (`npm run build` in wizkit/packages/desktop/vista).
    // The page restores the workspace it saved, opening its other windows from JS; on a first run it
    // opens a second window of its own. For distribution, apps will set their own webRoot
    auto view = new WebView({
        .x = 100,
        .y = 100,
        .webRoot = argc > 1 ? argv[1] : L"D:/Workspace/wizkit/packages/desktop/vista/build"
    });

    std::wstring url = L"https://web.local/" + std::wstring(argc > 2 ? argv[2] : L"index.html");
    logger.info(L"Navigating to: " + url);
    view->navigateTo(url);

    // the main window, and every window opened from it
    WebView::joinAll();
    logger.info("Application shutting down");
    return 0;
}
