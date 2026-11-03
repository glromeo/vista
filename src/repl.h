#pragma once
#include <memory>
#include <string>

class WebView;
struct DevTools;

// A REPL over a named pipe, \\.\pipe\vista-<name>, through which an agent drives the windows as
// DevTools would: evaluates script, reads the accessibility tree, clicks and types, takes screenshots,
// reads the console and the network log. Commands go one per message - see vistactl - and run over
// WebView2's own DevTools protocol (CallDevToolsProtocolMethod): no remote debugging port.
class Repl {
public:
  // Starts serving the pipe; once per process, later calls are ignored
  static void start(std::wstring name);
  // Reads VISTA_REPL, once: set, the REPL starts under that name ("vista" for "1" or empty)
  static void startFromEnvironment();
  // A new window's DevTools state, or null while the REPL is off
  static std::shared_ptr<DevTools> attachable();
  // UI thread, once the view is ready: subscribes to what the console and network commands report
  static void attach(const WebView* window);
  // From the window's destructor: waits for a command running against it to finish
  static void detach(const WebView* window);

  // How the commands reach into a window: Repl is WebView's friend, and so are its members
  struct W;
};
