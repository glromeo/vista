#include "webview.h"
#include "logger.h"
#include <string>


// stories [--repl[=name]] [url] - @wizkit/components' story viewer, served by its dev server: `npm start`
// in wizkit/packages/components first. Its popups (Dropdown) are unbounded elements, drawn past the window.
// --repl serves the REPL (docs/repl.md) as \\.\pipe\vista-<name>, "vista" by default
int wmain(int argc, wchar_t** argv)
{
    logger.setLevel(LogLevel::DEBUG);

    // see docs/unbounded-elements.md
    WebView::setBrowserArguments(L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb");

    std::wstring repl, url = L"http://localhost:3000/stories.html";
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--repl") repl = L"vista";
        else if (a.starts_with(L"--repl=")) repl = a.substr(7);
        else url = a;
    }

    auto view = new WebView({.width = 1400, .height = 900, .repl = repl});

    logger.info(L"Navigating to: " + url);
    view->navigateTo(url);

    WebView::joinAll();
    return 0;
}
