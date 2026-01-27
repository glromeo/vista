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

    // Point to source web/ directory for development
    // For distribution, apps will set their own webRoot
    auto view = new WebView({
        .webRoot = L"D:/Workspace/vista/web"
    });

    logger.info("Navigating to: https://web.local/index.html");
    view->navigateTo(L"https://web.local/index.html");

    auto view2 = new WebView({
        .webRoot = L"D:/Workspace/vista/web"
    });

    logger.info("Navigating to: https://web.local/index.html");
    view2->navigateTo(L"https://web.local/index.html");


    // Create floating window with same content
    // auto view2 = new WebView({
    //   .floating = true,
    //   .webRoot = L"D:/Workspace/vista/web"
    // });
    // view2->navigateTo(L"https://web.local/");

    view->join();
    logger.info("Application shutting down");
    return 0;
}
