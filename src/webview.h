#pragma once
#include <dwmapi.h>
#include <future>
#include <queue>
#include <string>
#include <thread>
#include <windows.h>
#include <wil/com.h>
#include "WebView2.h"

#include "sync.h"

enum {
  WM_READY = WM_APP + 1,
  WM_TASK,
};

struct Options {
  bool floating = false;
  std::wstring webRoot = L"web";  // Path to web content directory (relative to executable or absolute)
};

struct Task {
  virtual ~Task() = default;
  virtual void run() = 0;
};

struct DragInfo {
  int startX;
  int startY;
  RECT startRect;
};

class WebView {
  std::thread uiThread;
  DWORD uiThreadId;

  std::mutex taskMutex;
  std::queue<std::unique_ptr<Task>> taskQueue;

  Options opts;

  void initProcessContext();
  HWND createWindow(int nWidth, int nHeight);
  HWND hWnd;
  static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

  wil::com_ptr<ICoreWebView2Environment> env;
  wil::com_ptr<ICoreWebView2Controller> ctrl;
  wil::com_ptr<ICoreWebView2> view;

  void onReady() const;
  void onResize() const;
  void onClose();

  template <typename FN>
  void postTask(FN&& fn);
  void processTasks();
  void postWndMsg(UINT msg, WPARAM wp, LPARAM lp);

  void setupResourceHandler() const;

  mutable std::unique_ptr<DragInfo> dragInfo;
  void dragStart(int startX, int startY) const;
  void dragMove(int startX, int startY) const;

public:
  explicit WebView(Options opts = {});
  ~WebView();
  void navigateTo(const std::wstring& url);
  void join();
  void close();
};
