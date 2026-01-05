# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

Vista is a lightweight, thread-safe WebView2 wrapper for Windows applications. It embeds Microsoft Edge WebView2 into native Windows applications using C++20, COM, and the Windows API.

## Build System

- **CMake 4.0+** required
- **C++20** standard
- **Platform**: Windows x64 only
- **Generator**: Visual Studio (MSVC toolchain)

### Build Commands

```bash
# Configure and build (Debug)
cmake -B cmake-build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build cmake-build-debug --config Debug

# Configure and build (Release)
cmake -B cmake-build-release -DCMAKE_BUILD_TYPE=Release
cmake --build cmake-build-release --config Release

# Run test executable
./cmake-build-debug/bin/Debug/test_main.exe
```

### Build Output

- **Static library**: `cmake-build-*/lib/vista.lib`
- **Test executable**: `cmake-build-*/bin/*/test_main.exe`

## Architecture

### Threading Model

Each `WebView` instance runs on **its own dedicated UI thread**:
- The UI thread is created in the constructor via `std::thread`
- COM is initialized as `COINIT_APARTMENTTHREADED` (required for WebView2)
- All WebView2 operations **must** execute on this thread
- Main thread communicates with UI thread via task queue

### Task Queue System

- Cross-thread operations use a thread-safe task queue (`std::queue<std::unique_ptr<Task>>`)
- Tasks are posted using `postTask(lambda)` from any thread
- Tasks are executed on the UI thread via `WM_TASK` message
- `processTasks()` dequeues and runs all pending tasks atomically
- `FNTask<FN>` template struct wraps lambdas as `Task` objects for type erasure

### Window Types

1. **Main Window**: Standard `WS_OVERLAPPEDWINDOW` with title bar and controls
2. **Floating Window**: Borderless, draggable via client-area hit-testing, uses DWM frame extension

Controlled via `Options.floating` flag passed to constructor.

### Local File Serving

Vista includes a resource handler for serving local files securely:
- **Virtual Host Mapping**: Uses `web.local` hostname for transparent local file access
- **Protocol Handler**: Registered via `ICoreWebView2_22::AddWebResourceRequestedFilter`
- **Security**: Prevents path traversal attacks via canonical path validation
- **MIME Detection**: Automatically sets Content-Type headers based on file extension
- **Web Root**: Configurable via `Options.webRoot` (defaults to `web/` directory)

Example URL: `https://web.local/index.html` → serves `{webRoot}/index.html`

### Lifecycle

1. Constructor spawns UI thread → initializes COM → creates WebView2 environment
2. `WM_READY` posted when WebView2 controller is ready
3. Virtual host mapping configured in `onReady()` using `ICoreWebView2_3::SetVirtualHostNameToFolderMapping`
4. Resource handler registered for custom protocol support
5. `navigateTo()` queues navigation task
6. `join()` blocks until UI thread exits
7. `close()` posts `WM_CLOSE` and joins thread
8. Destructor calls `close()` and releases COM pointers

### Key Files

- **src/webview.h/cpp**: Main WebView class (328 lines), window procedures, task queue
- **src/handlers/resources.cpp**: Resource handler for local file serving (147 lines)
- **src/sync.h/cpp**: Condition variable wrapper (currently unused in main code)
- **test/main.cpp**: Minimal test (19 lines) creating normal and floating windows
- **test/example.cpp**: Comprehensive reference implementation (237 lines) showing direct WebView2 API usage
- **web/***: Default web content (HTML/CSS/JS) served by the application

## Dependencies

### WebView2 SDK
- Located in `sdk/webview2/`
- Static lib: `sdk/webview2/build/native/x64/WebView2LoaderStatic.lib`
- Headers: `sdk/webview2/build/native/include/WebView2.h`

### WIL (Windows Implementation Library)
- Located in `sdk/wil/`
- Used for `wil::com_ptr<T>` smart COM pointers
- Headers: `sdk/wil/include/wil/*.h`

### System Libraries
- `ole32.lib` (COM)
- `user32.lib` (Windows API)
- `comctl32.lib` (Common Controls)
- `dwmapi.lib` (Desktop Window Manager - for floating window transparency)
- `shlwapi.lib` (Shell Lightweight API - for path operations in resource handler)

## Code Patterns

### Configuration with Options Struct

```cpp
struct Options {
  bool floating = false;              // Create borderless floating window
  std::wstring webRoot = L"web";      // Web content directory (relative or absolute)
};

// Usage
Options opts;
opts.floating = true;
opts.webRoot = L"D:/myapp/html";
WebView view(opts);
```

### Posting Tasks to UI Thread

```cpp
postTask([this, capture] {
  // This lambda runs on the UI thread
  // Safe to call WebView2 methods here
  view->Navigate(url.c_str());
});
```

### Window Message Flow

1. External call (e.g., `navigateTo()`)
2. Creates task and adds to queue
3. Posts `WM_TASK` to UI thread window
4. Window procedure receives `WM_TASK`
5. Calls `processTasks()` which executes queued tasks

### COM Pointer Management

- Use `wil::com_ptr<T>` for all COM interfaces
- Call `.reset()` to release references
- Never manually call `AddRef()`/`Release()`

### Local File Access Patterns

```cpp
// Serve local files via virtual host mapping
view.navigateTo(L"https://web.local/index.html");  // Serves {webRoot}/index.html
view.navigateTo(L"https://web.local/assets/app.js"); // Serves {webRoot}/assets/app.js

// Security: Prevents access outside webRoot
// ❌ https://web.local/../../../etc/passwd → 404 (blocked by path traversal check)
```

## Important Notes

- **Single-threaded WebView2**: All `view`, `ctrl`, `env` operations happen on UI thread
- **No git repo**: This directory is not initialized as a git repository
- **Unicode**: Project uses Unicode (`-DUNICODE -D_UNICODE`)
- **Position-independent code**: Enabled for static library compatibility with CGO
- **Floating windows**: Use DWM APIs to extend frame into client area for borderless look
- **WebView2 Interfaces**: Uses `ICoreWebView2_3` for virtual host mapping and `ICoreWebView2_22` for resource filtering
- **Supported MIME Types**: HTML, CSS, JavaScript, JSON, PNG, JPG, GIF, SVG, WOFF/WOFF2, ICO, MP4, WebM, OGG, PDF
- **Security**: Path traversal attacks prevented via `PathCanonicalize()` and path prefix validation
