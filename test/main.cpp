#include "webview.h"
#include "logger.h"
#include <windows.h>
#include <iostream>
#include <string>
#include <vector>


// test_main [--repl[=name]] [webRoot [page]] - e.g. `test_main web unbounded.html` for the unbounded-element
// probe. --repl serves the REPL (docs/repl.md) as \\.\pipe\vista-<name>, "vista" by default
int wmain(int argc, wchar_t** argv)
{
    // Set log level (default is INFO)
    // logger.setLevel(LogLevel::DEBUG);  // Uncomment to see debug messages
    logger.setLevel(LogLevel::TRACE); // See all messages

    logger.info("Vista WebView2 application starting...");

    std::wstring repl;
    std::vector<std::wstring> args;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--repl") repl = L"vista";
        else if (a.starts_with(L"--repl=")) repl = a.substr(7);
        else args.push_back(a);
    }

    // Unbounded elements (el.showUnboundedElement()): elements drawn in a popup surface of their own,
    // past the window's bounds. The --enable-blink-features switches don't expose the API; this does
    WebView::setBrowserArguments(L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb");

    // The wizkit vista-dock example's release build (`npm run build` in wizkit/packages/desktop/vista).
    // The page restores the workspace it saved, opening its other windows from JS; on a first run it
    // opens a second window of its own. For distribution, apps will set their own webRoot
    auto view = new WebView({
        .x = 100,
        .y = 100,
        .webRoot = args.size() > 0 ? args[0] : L"D:/Workspace/wizkit/packages/desktop/vista/build",
        .repl = repl,
    });

    std::wstring url = L"https://web.local/" + (args.size() > 1 ? args[1] : std::wstring(L"index.html"));
    logger.info(L"Navigating to: " + url);
    view->navigateTo(url);

    // the main window, and every window opened from it
    WebView::joinAll();
    logger.info("Application shutting down");
    return 0;
}
