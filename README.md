# WebView Architecture Overview

This WebView implementation provides a **lightweight, thread-safe wrapper around WebView2** for embedding a browser inside a Windows application. It is designed for **single-threaded UI execution** with a task queue and active message dispatch. The architecture emphasizes simplicity, reentrancy, and safe COM usage.

---

## 1. Threading Model

* Each `WebView` instance creates its **own UI thread** using `std::thread`.

* The UI thread is responsible for:

    * Creating and managing the main window (`HWND`)
    * Hosting the WebView2 environment and controller
    * Running the message loop (`GetMessageW`)
    * Executing queued tasks safely

* COM is initialized on this thread with `CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)` to ensure **apartment-threaded COM** for WebView2.

---

## 2. Window Management

* Two window types are supported:

    1. **Main Window** (`WS_OVERLAPPEDWINDOW`)
    2. **Floating Window** (customized borders, draggable client area)

* Windows are created with `CreateWindowExW`, and the `WebView*` pointer is stored in `GWLP_USERDATA` for message callbacks.

* Window procedures (`WndProc`) handle:

    * Resize (`WM_SIZE`)
    * Dragging and custom non-client area for floating windows (`WM_NCHITTEST`, `WM_NCCALCSIZE`)
    * Cleanup on destroy (`WM_DESTROY`)

---

## 3. Task Queue

* Tasks are posted to the UI thread using `PostThreadMessageW`.
* Task objects inherit from a `Task` base class with a virtual `run()` method.
* Generic lambda tasks are wrapped in `FNTask<FN>` objects and allocated on the heap.
* The UI thread processes tasks in the message loop, ensuring all interactions with WebView2 happen **on the same thread**.

---

## 4. WebView2 Integration

* WebView2 environment is created asynchronously using `CreateCoreWebView2EnvironmentWithOptions`.

* Once ready:

    * `ICoreWebView2Controller` is created
    * `ICoreWebView2` view pointer is retrieved
    * A “ready” message (`ON_READY`) is posted to the UI thread

* Navigation, resizing, and other WebView operations are **always executed via tasks** on the UI thread.

---

## 5. Lifecycle Management

* `close()` is reentrant and safely posts `WM_CLOSE` to the window.
* Cleanup in `onClose()`:

    * Releases `view`, `ctrl`, and `env` COM pointers
    * Sets them to `nullptr` to avoid dangling references
* The UI thread is joined in the destructor to ensure orderly shutdown.

---

## 6. Safety Features

* **Thread-safe task execution**: All WebView2 operations happen on the UI thread.
* **Active wait loops**: Methods like `waitReady()` can ensure the view is ready before executing tasks.
* **Heap-allocated tasks**: Avoids large lambda copies on the stack.
* **Minimal spin loops**: Used only for initialization, bounded by a fixed iteration count.

---

## 7. Key Advantages

* Fully **reentrant close and navigation**
* Simple **task queue model** with explicit thread affinity
* Lightweight **COM-safe wrapper**
* Customizable floating windows with drag and hit-testing
* Easy integration for applications needing embedded browser functionality

---

### Usage Example

```cpp
int main() {
  auto view = new WebView();
  view->navigateTo(L"https://www.google.com/search?igu=1");
  view->join();
  return 0;
}
```

---

This architecture is suitable for **Windows applications** that need **isolated browser instances** with **explicit thread control** and minimal dependencies.
