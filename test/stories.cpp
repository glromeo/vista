#include "webview.h"
#include "logger.h"
#include <string>


// stories [url] - @wizkit/components' story viewer, served by its dev server: `npm start` in
// wizkit/packages/components first. Its popups (Dropdown) are unbounded elements, drawn past the window
int wmain(int argc, wchar_t** argv)
{
    logger.setLevel(LogLevel::DEBUG);

    // see docs/unbounded-elements.md
    WebView::setBrowserArguments(L"--enable-features=UnsafeUnboundedElementOnTheOpenWeb");

    auto view = new WebView({.width = 1400, .height = 900});

    std::wstring url = argc > 1 ? argv[1] : L"http://localhost:3000/stories.html";
    logger.info(L"Navigating to: " + url);
    view->navigateTo(url);

    WebView::joinAll();
    return 0;
}
