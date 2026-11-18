#include "repl.h"
#include "webview.h"
#include "logger.h"
#include <wrl.h>
#include <wincrypt.h>
#include <wincodec.h>
#include <shellscalingapi.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

using namespace Microsoft::WRL;
using namespace std::chrono;
using rapidjson::Document;
using rapidjson::Value;

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Wire protocol, on \\.\pipe\vista-<name> in message mode:
//   request:  a JSON array of strings, the command's words  ["click", "12"]
//   response: {"ok": true|false, "text": "..."}
// A connection may send any number of requests, one at a time. vistactl is the client.
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

namespace {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The page is blocked on a dialog: not an Error, so that what tries something else on an Error doesn't
// try it against a page that can't answer
struct Blocked : std::runtime_error {
  Blocked(int window, std::string dialog)
      : std::runtime_error(std::format("the page is blocked on {} - answer it with `dialog accept [text]` or `dialog dismiss`", dialog)),
        window(window),
        dialog(std::move(dialog)) {}
  int window;
  std::string dialog;  // an alert: "hello"
};

std::string utf8(std::wstring_view s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  std::string out(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::wstring wide(std::string_view s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring out(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
  return out;
}

// rapidjson asserts - aborting - on a getter of the wrong type: everything read goes through these
const Value* member(const Value& v, const char* key) {
  if (!v.IsObject()) return nullptr;
  auto it = v.FindMember(key);
  return it == v.MemberEnd() ? nullptr : &it->value;
}

const Value& path(const Value& v, std::initializer_list<const char*> keys) {
  static const Value null;
  const Value* at = &v;
  for (auto key : keys) {
    at = member(*at, key);
    if (!at) return null;
  }
  return *at;
}

std::string str(const Value& v, std::initializer_list<const char*> keys = {}, std::string fallback = "") {
  const Value& at = path(v, keys);
  return at.IsString() ? std::string(at.GetString(), at.GetStringLength()) : fallback;
}

double num(const Value& v, std::initializer_list<const char*> keys = {}, double fallback = 0) {
  const Value& at = path(v, keys);
  return at.IsNumber() ? at.GetDouble() : fallback;
}

bool flag(const Value& v, std::initializer_list<const char*> keys = {}) {
  const Value& at = path(v, keys);
  return at.IsBool() && at.GetBool();
}

std::string serialize(const Value& v, bool pretty = false) {
  rapidjson::StringBuffer buffer;
  if (pretty) {
    rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
    writer.SetIndent(' ', 2);
    v.Accept(writer);
  } else {
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    v.Accept(writer);
  }
  return {buffer.GetString(), buffer.GetSize()};
}

// A JSON string literal
std::string quote(std::string_view s) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.String(s.data(), static_cast<rapidjson::SizeType>(s.size()));
  return buffer.GetString();
}

std::string fmt(double d) {
  return d == static_cast<long long>(d) ? std::to_string(static_cast<long long>(d)) : std::format("{:.2f}", d);
}

std::string join(const std::vector<std::string>& words, size_t from, const char* sep = " ") {
  std::string out;
  for (size_t i = from; i < words.size(); i++) {
    if (i > from) out += sep;
    out += words[i];
  }
  return out;
}

bool isInteger(const std::string& s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

int integer(const std::string& s, const char* what) {
  if (!isInteger(s)) throw Error(std::format("{} must be a number: {}", what, s));
  return std::stoi(s);
}

}  // namespace

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Per-window state
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

struct Request {
  std::string id, method, url, type, mime, error;
  std::string session;  // of the frame's process that sent it: where its body is asked for
  int status = 0;
  double size = -1;
  bool done = false;
};

// A DOM node: its backend id, in the DevTools session of its frame's process - "" the page's own; a
// cross-site iframe runs in a process of its own, with a session of its own
struct NodeRef {
  int backend = 0;
  std::string session;
};

struct DevTools {
  static constexpr size_t MAX_CONSOLE = 1000;

  // The out-of-process frames, auto-attached (Target.setAutoAttach): each one's session, the session it
  // was attached from (its parent frame's), its target id - which is its frame id - and URL
  struct Frame {
    std::string session, parent, targetId, url;
  };
  std::vector<Frame> frames;  // under the mutex
  // Every frame's page script context, for `eval --frame`: frame id -> session, execution context id
  std::map<std::string, std::pair<std::string, int>> contexts;  // under the mutex
  static constexpr size_t MAX_NETWORK = 1000;

  std::mutex mutex;  // the logs: written on the UI thread, read by the REPL's
  // A console message, an exception, a navigation...: `console` lists them by number, `console <#n>`
  // shows one with its stack and its object arguments, expanded from the page while they live
  struct Message {
    int n;
    std::string text, stack;
    std::vector<std::string> objects;  // RemoteObject ids of its arguments, or of the exception
  };
  std::deque<Message> console;
  int messages = 0;
  std::deque<std::pair<int, Request>> network;  // by the number `network` shows
  int requests = 0;
  steady_clock::time_point lastRequest;  // when a request last started or ended: `wait --idle`
  std::atomic<int> navigations{0};
  std::string lastNavigation;  // how the last one ended
  // An alert, confirm, prompt or beforeunload dialog the page is blocked on, until `dialog` answers it
  struct Dialog {
    std::string type, message, defaultPrompt;
    std::string session;  // of the frame that opened it: where it's answered
  };
  std::optional<Dialog> dialog;

  // the REPL's thread only, under the command lock: uid -> DOM node
  std::unordered_map<int, NodeRef> uids;
  // and what `emulate` set, as it shows it - DevTools has no getters for overrides: kind -> shown
  std::map<std::string, std::string> emulation;
  std::map<std::string, std::string> mediaFeatures;  // name -> value; "media" for the media type
  std::map<std::string, std::string> permissions;    // name -> granted, denied or prompt
  std::string composition;                           // `ime`: the text being composed, for `ime commit`

  std::vector<wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceiver>> receivers;

  // `events listen`: what's buffered, the last MAX_EVENTS events, by the number `events` shows
  static constexpr size_t MAX_EVENTS = 1000;
  struct Event {
    int n;
    std::string name, json;
  };
  std::deque<Event> events;
  int eventCount = 0;
  struct Listener {
    wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    EventRegistrationToken token;
  };
  std::map<std::string, Listener> listeners;  // the UI thread's, but for their names: under the mutex

  // Downloads, from DownloadStarting: state written on the UI thread, read under the mutex
  struct Download {
    int n;
    std::string uri, mime, path, state = "in progress", reason;
    long long received = 0, total = -1;
    bool waited = false;  // returned by `downloads wait` already
  };
  std::deque<Download> downloads;
  int downloadCount = 0;
  std::wstring downloadDir;  // `downloads to`: where they go, without WebView2's download flyout; empty: its default
  std::vector<wil::com_ptr<ICoreWebView2DownloadOperation>> operations;  // UI thread: kept while their events matter

  Download* download(int n) {
    for (auto& d : downloads) {
      if (d.n == n) return &d;
    }
    return nullptr;
  }

  // `trace`: Tracing.dataCollected's events, joined by commas, until Tracing.tracingComplete
  bool tracing = false;
  std::string trace;
  size_t traceEvents = 0;
  std::atomic<bool> traceComplete{false};

  void log(std::string text, std::string stack = "", std::vector<std::string> objects = {}) {
    std::lock_guard lock(mutex);
    console.push_back({++messages, std::move(text), std::move(stack), std::move(objects)});
    if (console.size() > MAX_CONSOLE) console.pop_front();
  }

  Request* request(const std::string& id) {
    for (auto it = network.rbegin(); it != network.rend(); ++it) {
      if (it->second.id == id) return &it->second;
    }
    return nullptr;
  }
};

namespace {

std::atomic<bool> enabled{false};
std::wstring pipeName;
// one command at a time, across connections; a window's destructor waits for it
std::mutex commandMutex;
int current = 0;  // the window commands go to by default; 0: the first one
int screenshots = 0;

// An object's properties, as far as its preview goes: {a: 1, b: Object}; empty without one
std::string preview(const Value& object) {
  const Value& props = path(object, {"preview", "properties"});
  if (!props.IsArray() || str(object, {"subtype"}) == "error") return "";
  const bool array = str(object, {"subtype"}) == "array";
  std::string shown;
  for (auto& p : props.GetArray()) {
    if (!shown.empty()) shown += ", ";
    std::string value = str(p, {"value"});
    if (str(p, {"type"}) == "string") value = quote(value);
    shown += array ? value : std::format("{}: {}", str(p, {"name"}), value);
  }
  if (flag(object, {"preview", "overflow"})) shown += ", ...";
  return array ? "[" + shown + "]" : "{" + shown + "}";
}

// A console argument as the console shows it
std::string describe(const Value& arg) {
  if (const Value* v = member(arg, "value")) {
    return v->IsString() ? std::string(v->GetString(), v->GetStringLength()) : serialize(*v);
  }
  if (auto u = str(arg, {"unserializableValue"}); !u.empty()) return u;
  if (auto p = preview(arg); !p.empty()) return p;
  if (auto d = str(arg, {"description"}); !d.empty()) return d;
  return str(arg, {"type"}, "?");
}

// A Runtime.StackTrace as DevTools shows it, its async parents included
std::string stackOf(const Value& trace) {
  std::string out;
  for (const Value* t = &trace; t && t->IsObject(); t = member(*t, "parent")) {
    if (t != &trace) out += std::format("  -- {} --\n", str(*t, {"description"}, "async"));
    const Value& frames = path(*t, {"callFrames"});
    if (!frames.IsArray()) continue;
    for (auto& f : frames.GetArray()) {
      const std::string fn = str(f, {"functionName"}), url = str(f, {"url"});
      out += std::format("  at {} ({}:{}:{})\n", fn.empty() ? "(anonymous)" : fn, url.empty() ? "<anonymous>" : url,
                         fmt(num(f, {"lineNumber"}) + 1), fmt(num(f, {"columnNumber"}) + 1));
    }
  }
  return out;
}

std::string where(const std::string& url, double line) {
  if (url.empty()) return "";
  return std::format("  ({}:{})", url, fmt(line + 1));
}

// An event, from the page's session ("") or an out-of-process frame's
void onEvent(DevTools& dt, const std::string& name, const Document& e, const std::string& session) {
  if (name.starts_with("Network.")) {
    std::lock_guard lock(dt.mutex);
    dt.lastRequest = steady_clock::now();
  }
  if (name == "Runtime.consoleAPICalled") {
    std::string text;
    std::vector<std::string> objects;
    if (const Value* args = member(e, "args"); args && args->IsArray()) {
      for (auto& arg : args->GetArray()) {
        if (!text.empty()) text += ' ';
        text += describe(arg);
        if (auto id = str(arg, {"objectId"}); !id.empty()) objects.push_back(id);
      }
    }
    const Value& frames = path(e, {"stackTrace", "callFrames"});
    std::string at;
    if (frames.IsArray() && !frames.Empty()) at = where(str(frames[0], {"url"}), num(frames[0], {"lineNumber"}));
    dt.log(std::format("[{}] {}{}", str(e, {"type"}, "log"), text, at), stackOf(path(e, {"stackTrace"})), std::move(objects));
  } else if (name == "Runtime.exceptionThrown") {
    const Value& d = path(e, {"exceptionDetails"});
    const Value& ex = path(d, {"exception"});
    // an Error's description is its stack; anything else thrown is shown by its properties
    std::string text = preview(ex);
    if (text.empty()) text = describe(ex);
    std::vector<std::string> objects;
    if (auto id = str(ex, {"objectId"}); !id.empty()) objects.push_back(id);
    dt.log(std::format("[exception] {} {}{}", str(d, {"text"}, "Uncaught"), text, where(str(d, {"url"}), num(d, {"lineNumber"}))),
           stackOf(path(d, {"stackTrace"})), std::move(objects));
  } else if (name == "Log.entryAdded") {
    const Value& entry = path(e, {"entry"});
    std::string url = str(entry, {"url"});
    dt.log(std::format("[{}] {}{}", str(entry, {"level"}), str(entry, {"text"}), url.empty() ? "" : "  (" + url + ")"));
  } else if (name == "Page.frameNavigated") {
    // an out-of-process frame is the top frame of its session
    if (session.empty() && !member(path(e, {"frame"}), "parentId")) dt.log("--- navigated to " + str(e, {"frame", "url"}));
  } else if (name == "Runtime.executionContextCreated") {
    const Value& c = path(e, {"context"});
    if (!flag(c, {"auxData", "isDefault"})) return;
    std::lock_guard lock(dt.mutex);
    dt.contexts[str(c, {"auxData", "frameId"})] = {session, static_cast<int>(num(c, {"id"}))};
  } else if (name == "Runtime.executionContextDestroyed" || name == "Runtime.executionContextsCleared") {
    const int id = static_cast<int>(num(e, {"executionContextId"}, -1));
    std::lock_guard lock(dt.mutex);
    std::erase_if(dt.contexts, [&](auto& c) { return c.second.first == session && (id < 0 || c.second.second == id); });
  } else if (name == "Target.attachedToTarget") {
    if (str(e, {"targetInfo", "type"}) != "iframe") return;
    std::lock_guard lock(dt.mutex);
    dt.frames.push_back({str(e, {"sessionId"}), session, str(e, {"targetInfo", "targetId"}), str(e, {"targetInfo", "url"})});
  } else if (name == "Target.detachedFromTarget") {
    std::lock_guard lock(dt.mutex);
    const std::string gone = str(e, {"sessionId"});
    std::erase_if(dt.frames, [&](auto& f) { return f.session == gone; });
    std::erase_if(dt.contexts, [&](auto& c) { return c.second.first == gone; });
  } else if (name == "Target.targetInfoChanged") {
    std::lock_guard lock(dt.mutex);
    for (auto& f : dt.frames) {
      if (f.targetId == str(e, {"targetInfo", "targetId"})) f.url = str(e, {"targetInfo", "url"});
    }
  } else if (name == "Page.javascriptDialogOpening") {
    DevTools::Dialog d{str(e, {"type"}), str(e, {"message"}), str(e, {"defaultPrompt"}), session};
    {
      std::lock_guard lock(dt.mutex);
      dt.dialog = d;
    }
    dt.log(std::format("[dialog] {} {}", d.type, quote(d.message)));
  } else if (name == "Page.javascriptDialogClosed") {
    std::lock_guard lock(dt.mutex);
    dt.dialog.reset();
  } else if (name == "Tracing.dataCollected") {
    const Value* value = member(e, "value");
    if (!value || !value->IsArray()) return;
    std::lock_guard lock(dt.mutex);
    for (auto& event : value->GetArray()) {
      if (dt.traceEvents++) dt.trace += ',';
      dt.trace += serialize(event);
    }
  } else if (name == "Tracing.tracingComplete") {
    dt.traceComplete = true;
  } else if (name == "Network.requestWillBeSent") {
    std::string url = str(e, {"request", "url"});
    if (url.starts_with("data:")) return;
    std::lock_guard lock(dt.mutex);
    // a redirect sends the same id again
    if (Request* r = dt.request(str(e, {"requestId"})); r && member(e, "redirectResponse")) {
      r->status = static_cast<int>(num(e, {"redirectResponse", "status"}));
      r->done = true;
    }
    Request r{.id = str(e, {"requestId"}), .method = str(e, {"request", "method"}), .url = url, .type = str(e, {"type"}), .session = session};
    dt.network.emplace_back(++dt.requests, std::move(r));
    if (dt.network.size() > DevTools::MAX_NETWORK) dt.network.pop_front();
  } else if (name == "Network.responseReceived") {
    std::lock_guard lock(dt.mutex);
    if (Request* r = dt.request(str(e, {"requestId"}))) {
      r->status = static_cast<int>(num(e, {"response", "status"}));
      r->mime = str(e, {"response", "mimeType"});
      if (r->type.empty()) r->type = str(e, {"type"});
    }
  } else if (name == "Network.loadingFinished") {
    std::lock_guard lock(dt.mutex);
    if (Request* r = dt.request(str(e, {"requestId"}))) {
      r->size = num(e, {"encodedDataLength"}, -1);
      r->done = true;
    }
  } else if (name == "Network.loadingFailed") {
    std::lock_guard lock(dt.mutex);
    if (Request* r = dt.request(str(e, {"requestId"}))) {
      r->error = flag(e, {"canceled"}) ? "canceled" : str(e, {"errorText"}, "failed");
      r->done = true;
    }
  }
}

}  // namespace

namespace {

// Where a download goes in `dir`: the name WebView2 made unique in its own folder, "file (2).txt", as
// it was, "file.txt", made unique in `dir` instead - against the files there and the downloads
// already given a name, which may not have started writing yet
std::wstring uniquePath(const std::wstring& dir, const std::wstring& suggested) {
  namespace fs = std::filesystem;
  const fs::path name = fs::path(suggested).filename();
  std::wstring stem = name.stem().wstring();
  const std::wstring ext = name.extension().wstring();
  if (stem.size() > 4 && stem.back() == L')') {
    if (auto open = stem.rfind(L" ("); open != std::wstring::npos && open + 2 < stem.size() - 1 &&
                                       std::all_of(stem.begin() + open + 2, stem.end() - 1, iswdigit)) {
      stem.erase(open);
    }
  }
  static std::mutex mutex;  // every window's downloads
  static std::set<std::wstring> given;
  std::lock_guard lock(mutex);
  for (int n = 0;; n++) {
    fs::path p = fs::path(dir) / (stem + (n ? std::format(L" ({})", n) : L"") + ext);
    if (!fs::exists(p) && !given.contains(p.wstring())) {
      given.insert(p.wstring());
      return p.wstring();
    }
  }
}

}  // namespace

std::shared_ptr<DevTools> REPL::attachable() {
  return enabled ? std::make_shared<DevTools>() : nullptr;
}

void REPL::attach(const WebView* window) {
  auto dt = window->devtools;
  auto& view = window->view;
  static const char* events[] = {
      "Runtime.consoleAPICalled", "Runtime.exceptionThrown", "Log.entryAdded", "Page.frameNavigated",
      "Page.javascriptDialogOpening", "Page.javascriptDialogClosed", "Tracing.dataCollected", "Tracing.tracingComplete",
      "Network.requestWillBeSent", "Network.responseReceived", "Network.loadingFinished", "Network.loadingFailed",
      "Runtime.executionContextCreated", "Runtime.executionContextDestroyed", "Runtime.executionContextsCleared",
      "Target.attachedToTarget", "Target.detachedFromTarget", "Target.targetInfoChanged",
  };
  // What the REPL needs of a session: the page's, or an out-of-process frame's once attached
  auto prepare = [window](const std::string& session) {
    auto view11 = window->view.try_query<ICoreWebView2_11>();
    auto call = [&](const wchar_t* method, const wchar_t* params) {
      if (session.empty()) window->view->CallDevToolsProtocolMethod(method, params, nullptr);
      else if (view11) view11->CallDevToolsProtocolMethodForSession(wide(session).c_str(), method, params, nullptr);
    };
    for (const wchar_t* domain : {L"Runtime.enable", L"Log.enable", L"Network.enable", L"Page.enable"}) call(domain, L"{}");
    // stacks through setTimeout, promises, events: `console <#n>` shows them
    call(L"Runtime.setAsyncCallStackDepth", L"{\"maxDepth\":32}");
    // its cross-site frames, as they come and go - each in a session of its own (flatten)
    call(L"Target.setAutoAttach", L"{\"autoAttach\":true,\"waitForDebuggerOnStart\":false,\"flatten\":true}");
  };
  for (const char* event : events) {
    wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
    if (FAILED(view->GetDevToolsProtocolEventReceiver(wide(event).c_str(), &receiver))) continue;
    std::string name = event;
    EventRegistrationToken token;
    receiver->add_DevToolsProtocolEventReceived(
        Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [dt, name, prepare](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args) -> HRESULT {
              wil::unique_cotaskmem_string json, id;
              std::string session;
              if (auto args2 = wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceivedEventArgs>(args)
                                   .try_query<ICoreWebView2DevToolsProtocolEventReceivedEventArgs2>();
                  args2 && SUCCEEDED(args2->get_SessionId(&id)) && id) {
                session = utf8(id.get());
              }
              if (SUCCEEDED(args->get_ParameterObjectAsJson(&json))) {
                Document e;
                if (e.Parse(utf8(json.get()).c_str()).HasParseError()) return S_OK;
                onEvent(*dt, name, e, session);
                if (name == "Target.attachedToTarget" && str(e, {"targetInfo", "type"}) == "iframe") prepare(str(e, {"sessionId"}));
              }
              return S_OK;
            }).Get(),
        &token);
    dt->receivers.push_back(std::move(receiver));
  }
  prepare("");
  if (auto view4 = view.try_query<ICoreWebView2_4>()) {
    DevTools* d = dt.get();  // the handlers run while the view lives, which the window's DevTools outlive
    EventRegistrationToken starting;
    view4->add_DownloadStarting(
        Callback<ICoreWebView2DownloadStartingEventHandler>(
            [d](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
              wil::com_ptr<ICoreWebView2DownloadOperation> op;
              args->get_DownloadOperation(&op);
              if (!op) return S_OK;
              std::wstring dir;
              {
                std::lock_guard lock(d->mutex);
                dir = d->downloadDir;
              }
              if (!dir.empty()) {
                wil::unique_cotaskmem_string path;
                args->get_ResultFilePath(&path);
                args->put_ResultFilePath(uniquePath(dir, path.get()).c_str());
                args->put_Handled(TRUE);  // no flyout
              }
              wil::unique_cotaskmem_string uri, mime, path;
              op->get_Uri(&uri);
              op->get_MimeType(&mime);
              args->get_ResultFilePath(&path);
              INT64 total = -1;
              op->get_TotalBytesToReceive(&total);
              int n;
              {
                std::lock_guard lock(d->mutex);
                n = ++d->downloadCount;
                d->downloads.push_back({.n = n, .uri = utf8(uri.get()), .mime = utf8(mime.get()), .path = utf8(path.get()), .total = total});
                if (d->downloads.size() > 100) d->downloads.pop_front();
              }
              d->log(std::format("[download] #{} {}", n, utf8(uri.get())));
              auto update = [d, n](ICoreWebView2DownloadOperation* op, IUnknown*) -> HRESULT {
                COREWEBVIEW2_DOWNLOAD_STATE state{};
                op->get_State(&state);
                INT64 received = 0, total = -1;
                op->get_BytesReceived(&received);
                op->get_TotalBytesToReceive(&total);
                wil::unique_cotaskmem_string path;
                op->get_ResultFilePath(&path);
                COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON reason{};
                op->get_InterruptReason(&reason);
                std::lock_guard lock(d->mutex);
                if (auto* dl = d->download(n)) {
                  dl->received = received;
                  dl->total = total;
                  if (path) dl->path = utf8(path.get());
                  dl->state = state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED     ? "completed"
                              : state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED ? "interrupted"
                                                                                 : "in progress";
                  if (state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED) dl->reason = std::format("reason {}", static_cast<int>(reason));
                }
                return S_OK;
              };
              EventRegistrationToken t;
              op->add_StateChanged(Callback<ICoreWebView2StateChangedEventHandler>(update).Get(), &t);
              op->add_BytesReceivedChanged(Callback<ICoreWebView2BytesReceivedChangedEventHandler>(update).Get(), &t);
              d->operations.push_back(op);
              if (d->operations.size() > 100) d->operations.erase(d->operations.begin());
              return S_OK;
            })
            .Get(),
        &starting);
    // A second download from a page asks the user first, in a WebView2 prompt DevTools can't answer
    // nor grant: once an agent took downloads over with `downloads to`, they're allowed
    EventRegistrationToken permission;
    view->add_PermissionRequested(
        Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [d](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
              COREWEBVIEW2_PERMISSION_KIND kind{};
              args->get_PermissionKind(&kind);
              if (kind != COREWEBVIEW2_PERMISSION_KIND_MULTIPLE_AUTOMATIC_DOWNLOADS) return S_OK;
              std::lock_guard lock(d->mutex);
              if (!d->downloadDir.empty()) args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
              return S_OK;
            })
            .Get(),
        &permission);
  }

  EventRegistrationToken token;
  view->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [dt](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
            BOOL success = FALSE;
            args->get_IsSuccess(&success);
            COREWEBVIEW2_WEB_ERROR_STATUS status{};
            args->get_WebErrorStatus(&status);
            {
              std::lock_guard lock(dt->mutex);
              dt->lastNavigation = success ? "ok" : std::format("failed (web error status {})", static_cast<int>(status));
            }
            dt->navigations++;
            return S_OK;
          }).Get(),
      &token);
}

void REPL::detach(const WebView*) {
  std::lock_guard lock(commandMutex);
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// Commands
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

namespace {

using Words = std::vector<std::string>;

// Options out of a command's words: `--name value` and bare `--flag`s
struct Args {
  Words words;
  std::map<std::string, std::string> options;

  Args(const Words& all, size_t from, std::set<std::string> withValue) {
    for (size_t i = from; i < all.size(); i++) {
      const std::string& w = all[i];
      if (w.starts_with("--") && w.size() > 2) {
        std::string name = w.substr(2);
        if (withValue.contains(name)) {
          if (i + 1 >= all.size()) throw Error("--" + name + " needs a value");
          options[name] = all[++i];
        } else {
          options[name] = "";
        }
      } else {
        words.push_back(w);
      }
    }
  }

  bool has(const std::string& name) const { return options.contains(name); }
  std::string get(const std::string& name, std::string fallback = "") const {
    auto it = options.find(name);
    return it == options.end() ? fallback : it->second;
  }
  int number(const std::string& name, int fallback) const {
    return has(name) ? integer(get(name), ("--" + name).c_str()) : fallback;
  }
};

constexpr int TIMEOUT_MS = 15000;

}  // namespace

struct REPL::W {
  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Windows

  static WebView* find(int id) {
    for (auto* w : WebView::windows()) {
      if (w->id == id && !w->closed) return w;
    }
    return nullptr;
  }

  // The window `@id` names, or else the selected one, or else the first
  static WebView* target(int id) {
    if (id) {
      if (auto* w = find(id)) return w;
      throw Error(std::format("no window {}", id));
    }
    if (auto* w = find(current)) return w;
    for (auto* w : WebView::windows()) {
      if (!w->closed) {
        current = w->id;
        return w;
      }
    }
    throw Error("no window is open");
  }

  static DevTools& dt(WebView* w) {
    if (!w->devtools) throw Error(std::format("window {} was created before the REPL was started", w->id));
    return *w->devtools;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // The UI thread

  static std::optional<DevTools::Dialog> dialogOf(WebView* w) {
    if (!w->devtools) return std::nullopt;
    std::lock_guard lock(w->devtools->mutex);
    return w->devtools->dialog;
  }

  static void throwIfBlocked(WebView* w) {
    if (auto d = dialogOf(w)) {
      throw Blocked(w->id, std::format("{} {}: {}", d->type == "alert" ? "an" : "a", d->type, quote(d->message)));
    }
  }

  // Until `f` is ready; `blockable`: gives up on a dialog opening, which keeps the page from answering
  template <typename T>
  static T wait(std::future<T>& f, WebView* w, int timeoutMs, const std::string& what, bool blockable = false) {
    const auto until = steady_clock::now() + milliseconds(timeoutMs);
    while (f.wait_for(milliseconds(20)) != std::future_status::ready) {
      if (w->closed) throw Error(std::format("window {} closed", w->id));
      if (blockable) throwIfBlocked(w);
      if (steady_clock::now() > until) throw Error(what + ": timed out");
    }
    return f.get();
  }

  // Runs `fn` on the window's UI thread - once its view is ready - and waits for what it returns
  template <typename FN>
  static auto onUi(WebView* w, FN fn, int timeoutMs = TIMEOUT_MS) -> decltype(fn()) {
    using T = decltype(fn());
    auto p = std::make_shared<std::promise<T>>();
    auto f = p->get_future();
    w->post([p, fn = std::move(fn)]() mutable {
      try {
        if constexpr (std::is_void_v<T>) {
          fn();
          p->set_value();
        } else {
          p->set_value(fn());
        }
      } catch (...) {
        p->set_exception(std::current_exception());
      }
    });
    return wait(f, w, timeoutMs, "the window");
  }

  struct Reply {
    std::promise<std::pair<HRESULT, std::string>> promise;
    std::atomic<bool> done{false};
    void set(HRESULT hr, std::string json) {
      if (!done.exchange(true)) promise.set_value({hr, std::move(json)});
    }
  };

  // A DevTools protocol method, through WebView2: no remote debugging port. In `session`, an
  // out-of-process frame's, or the page's
  static Document cdp(WebView* w, const std::string& method, const std::string& params = "{}", int timeoutMs = TIMEOUT_MS,
                      const std::string& session = "") {
    auto reply = std::make_shared<Reply>();
    auto f = reply->promise.get_future();
    w->post([w, reply, m = wide(method), ps = wide(params), s = wide(session)] {
      if (!w->view) return reply->set(E_ABORT, R"({"message":"window closed"})");
      auto done = Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([reply](HRESULT hr, LPCWSTR json) -> HRESULT {
        reply->set(hr, json ? utf8(json) : "");
        return S_OK;
      });
      HRESULT hr = E_NOINTERFACE;
      if (s.empty()) hr = w->view->CallDevToolsProtocolMethod(m.c_str(), ps.c_str(), done.Get());
      else if (auto view11 = w->view.try_query<ICoreWebView2_11>()) hr = view11->CallDevToolsProtocolMethodForSession(s.c_str(), m.c_str(), ps.c_str(), done.Get());
      if (FAILED(hr)) reply->set(hr, "");
    });
    // a dialog blocks the page, and with it most methods: they'd time out
    auto [hr, json] = wait(f, w, timeoutMs, method, !method.starts_with("Page.handleJavaScriptDialog"));
    Document d;
    d.Parse(json.c_str());
    if (FAILED(hr)) {
      std::string message = d.HasParseError() ? json : str(d, {"error", "message"}, str(d, {"message"}, json));
      throw Error(std::format("{}: {}", method, message.empty() ? std::format("error {:#x}", static_cast<unsigned>(hr)) : message));
    }
    if (d.HasParseError()) throw Error(method + ": unreadable reply");
    return d;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Script

  // A RemoteObject as the REPL prints it
  static std::string show(const Value& r) {
    if (const Value* v = member(r, "value")) return serialize(*v, v->IsObject() || v->IsArray());
    std::string type = str(r, {"type"});
    if (type == "undefined") return "undefined";
    if (auto u = str(r, {"unserializableValue"}); !u.empty()) return u;
    return str(r, {"description"}, type);
  }

  static void throwIfException(const Document& d) {
    if (const Value* ex = member(d, "exceptionDetails")) {
      throw Error(str(*ex, {"exception", "description"}, str(*ex, {"text"}, "exception")));
    }
  }

  // A frame's page script context: its session, its execution context id; none - the page's main frame
  struct Context {
    std::string session;
    int id = 0;
  };

  // In the page's main frame - or `in` a frame's context - as the DevTools console runs it: top-level
  // await, user activation
  static Document evaluate(WebView* w, const std::string& expression, bool byValue = true, int timeoutMs = TIMEOUT_MS,
                           const Context* in = nullptr) {
    auto d = cdp(w, "Runtime.evaluate",
                 std::format(R"({{"expression":{},"awaitPromise":true,"returnByValue":{},"userGesture":true,"replMode":true{}}})",
                             quote(expression), byValue, in ? std::format(R"(,"contextId":{})", in->id) : ""),
                 timeoutMs, in ? in->session : "");
    throwIfException(d);
    return d;
  }

  // `fn` called with the element as its first argument; `args`, JSON CallArguments, after it
  static Document callOn(WebView* w, const NodeRef& node, const std::string& fn, const std::string& args = "", bool byValue = true) {
    auto resolved = cdp(w, "DOM.resolveNode", std::format(R"({{"backendNodeId":{}}})", node.backend), TIMEOUT_MS, node.session);
    std::string objectId = str(resolved, {"object", "objectId"});
    if (objectId.empty()) throw Error("the element is gone - take a snapshot again");
    auto d = cdp(w, "Runtime.callFunctionOn",
                 std::format(R"({{"objectId":{},"functionDeclaration":{},"arguments":[{{"objectId":{}}}{}],"returnByValue":{},"awaitPromise":true,"userGesture":true}})",
                             quote(objectId), quote(fn), quote(objectId), args.empty() ? "" : "," + args, byValue),
                 TIMEOUT_MS, node.session);
    throwIfException(d);
    return d;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Elements: a uid from the last snapshot, a CSS selector, or a point "x,y" in CSS px of the viewport

  struct Point {
    double x, y;
  };

  static std::optional<Point> parsePoint(const std::string& s) {
    auto comma = s.find(',');
    if (comma == std::string::npos) return std::nullopt;
    try {
      size_t a = 0, b = 0;
      std::string xs = s.substr(0, comma), ys = s.substr(comma + 1);
      double x = std::stod(xs, &a), y = std::stod(ys, &b);
      if (a == xs.size() && b == ys.size()) return Point{x, y};
    } catch (...) {
    }
    return std::nullopt;
  }

  static NodeRef nodeOf(WebView* w, const std::string& target) {
    if (isInteger(target)) {
      auto& uids = dt(w).uids;
      auto it = uids.find(std::stoi(target));
      if (it == uids.end() || !it->second.backend) throw Error(std::format("no element has uid {} - take a snapshot", target));
      return it->second;
    }
    // a selector, in the page or in a same-origin frame in it
    auto d = evaluate(w,
                      "(() => { const sel = " + quote(target) + ";"
                      " const find = doc => { const el = doc.querySelector(sel); if (el) return el;"
                      "   for (const f of doc.querySelectorAll('iframe, frame')) {"
                      "     try { const r = f.contentDocument && find(f.contentDocument); if (r) return r; } catch {} }"
                      "   return null; };"
                      " return find(document); })()",
                      false);
    std::string objectId = str(d, {"result", "objectId"});
    if (objectId.empty()) throw Error("no element matches " + target);
    auto node = cdp(w, "DOM.describeNode", std::format(R"({{"objectId":{}}})", quote(objectId)));
    return {static_cast<int>(num(node, {"node", "backendNodeId"})), ""};
  }

  // The <iframe>s and <frame>s of a session's document - same-process frames' and shadow roots'
  // included: frame id -> the element's backend id
  static std::unordered_map<std::string, int> frameOwners(WebView* w, const std::string& session) {
    auto d = cdp(w, "DOM.getDocument", R"({"depth":-1,"pierce":true})", 30000, session);
    std::unordered_map<std::string, int> owners;
    auto walk = [&](auto& self, const Value& node) -> void {
      // a frame's own <html> carries its frameId too
      const std::string name = str(node, {"nodeName"});
      if (auto frame = str(node, {"frameId"}); !frame.empty() && (name == "IFRAME" || name == "FRAME")) {
        owners[frame] = static_cast<int>(num(node, {"backendNodeId"}));
      }
      for (const char* key : {"children", "shadowRoots"}) {
        if (const Value* kids = member(node, key); kids && kids->IsArray()) {
          for (auto& kid : kids->GetArray()) self(self, kid);
        }
      }
      if (const Value* doc = member(node, "contentDocument")) self(self, *doc);
    };
    walk(walk, path(d, {"root"}));
    return owners;
  }

  static std::optional<DevTools::Frame> frameOf(WebView* w, const std::string& session) {
    DevTools& d = dt(w);
    std::lock_guard lock(d.mutex);
    for (auto& f : d.frames) {
      if (f.session == session) return f;
    }
    return std::nullopt;
  }

  // Where an out-of-process frame's viewport is in the page's, in CSS px, scrolling its <iframe> into
  // view: what its session's coordinates are offset by. {0, 0} for the page's own session
  static Point offsetOf(WebView* w, const std::string& session) {
    if (session.empty()) return {0, 0};
    auto frame = frameOf(w, session);
    if (!frame) throw Error("the element's frame is gone - take a snapshot again");
    auto owners = frameOwners(w, frame->parent);
    auto owner = owners.find(frame->targetId);
    if (owner == owners.end()) throw Error("the element's frame is gone - take a snapshot again");
    const Point base = offsetOf(w, frame->parent);
    try {
      cdp(w, "DOM.scrollIntoViewIfNeeded", std::format(R"({{"backendNodeId":{}}})", owner->second), TIMEOUT_MS, frame->parent);
    } catch (const Error&) {
    }
    auto box = cdp(w, "DOM.getBoxModel", std::format(R"({{"backendNodeId":{}}})", owner->second), TIMEOUT_MS, frame->parent);
    const Value& content = path(box, {"model", "content"});
    if (!content.IsArray() || content.Size() < 2 || !content[0].IsNumber() || !content[1].IsNumber()) {
      throw Error("the element's frame is not rendered");
    }
    return {base.x + content[0].GetDouble(), base.y + content[1].GetDouble()};
  }

  // The offset from the main frame's viewport of the frame a node is in: what a box measured in the
  // page needs (DOM.getContentQuads already reports one in the main frame's viewport)
  static Point frameOffset(WebView* w, const NodeRef& node) {
    Point offset{0, 0};
    // the <iframe>s the element is in, innermost first, as boxes in their own frames - up to its
    // process' top frame, or a cross-origin one (frameElement is null across origins)
    auto d = callOn(w, node,
                    "el => { const boxes = []; let win = el.ownerDocument.defaultView;"
                    "  while (win && win.frameElement) {"
                    "    const f = win.frameElement, r = f.getBoundingClientRect(), s = getComputedStyle(f);"
                    "    boxes.push([r.left + f.clientLeft + parseFloat(s.paddingLeft), r.top + f.clientTop + parseFloat(s.paddingTop)]);"
                    "    win = f.ownerDocument.defaultView; }"
                    "  return boxes; }");
    const Value& boxes = path(d, {"result", "value"});
    if (boxes.IsArray()) {
      for (auto& b : boxes.GetArray()) {
        if (b.IsArray() && b.Size() == 2 && b[0].IsNumber() && b[1].IsNumber()) {
          offset.x += b[0].GetDouble();
          offset.y += b[1].GetDouble();
        }
      }
    }
    return offset;
  }

  struct Box {
    double left, top, right, bottom;
  };

  // Scrolled into view; in CSS px of the main frame's viewport. Quads come in the viewport of the
  // node's process' top frame: the page's, or an out-of-process frame's, offset by where it is
  static Box boxOf(WebView* w, const NodeRef& node, const std::string& target) {
    const Point base = offsetOf(w, node.session);
    try {
      cdp(w, "DOM.scrollIntoViewIfNeeded", std::format(R"({{"backendNodeId":{}}})", node.backend), TIMEOUT_MS, node.session);
    } catch (const Error&) {
    }
    Document d;
    try {
      d = cdp(w, "DOM.getContentQuads", std::format(R"({{"backendNodeId":{}}})", node.backend), TIMEOUT_MS, node.session);
    } catch (const Error&) {
      // a text node - a snapshot's StaticText - has no quads of its own: its range's box, from the
      // page, in its frame
      auto r = callOn(w, node,
                      "n => { const el = n.nodeType === 1 ? n : n.parentElement; el?.scrollIntoView({block: 'nearest'});"
                      "  const range = n.ownerDocument.createRange(); range.selectNodeContents(n);"
                      "  const b = n.nodeType === 1 ? n.getBoundingClientRect() : range.getBoundingClientRect();"
                      "  return [b.left, b.top, b.right, b.bottom]; }");
      const Value& b = path(r, {"result", "value"});
      if (!b.IsArray() || b.Size() != 4 || !b[0].IsNumber() || !b[1].IsNumber() || !b[2].IsNumber() || !b[3].IsNumber() ||
          b[2].GetDouble() <= b[0].GetDouble()) {
        throw Error(target + " is not rendered");
      }
      Point offset = frameOffset(w, node);
      offset = {offset.x + base.x, offset.y + base.y};
      return {b[0].GetDouble() + offset.x, b[1].GetDouble() + offset.y, b[2].GetDouble() + offset.x, b[3].GetDouble() + offset.y};
    }
    const Value& quads = path(d, {"quads"});
    if (!quads.IsArray() || quads.Empty() || !quads[0].IsArray() || quads[0].Size() < 8) {
      throw Error(target + " is not rendered");
    }
    Box box{1e9, 1e9, -1e9, -1e9};
    for (rapidjson::SizeType i = 0; i < 8; i += 2) {
      if (!quads[0][i].IsNumber() || !quads[0][i + 1].IsNumber()) throw Error(target + ": unreadable box");
      double x = quads[0][i].GetDouble(), y = quads[0][i + 1].GetDouble();
      box = {std::min(box.left, x), std::min(box.top, y), std::max(box.right, x), std::max(box.bottom, y)};
    }
    return {box.left + base.x, box.top + base.y, box.right + base.x, box.bottom + base.y};
  }

  static Point pointOf(WebView* w, const std::string& target) {
    if (auto p = parsePoint(target)) return *p;
    Box b = boxOf(w, nodeOf(w, target), target);
    return {(b.left + b.right) / 2, (b.top + b.bottom) / 2};
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Input: through DevTools by default - hit-tested in the page, so it reaches an unbounded popup also
  // past the window's edge (Edge 156) - or, with --native, real input at the point on screen

  static void mouse(WebView* w, const char* type, Point p, const char* button = "none", int clicks = 0, double dx = 0, double dy = 0) {
    const std::string_view t = type, b = button;
    const int buttons = t != "mouseReleased" && b != "none" ? (b == "right" ? 2 : 1) : 0;
    cdp(w, "Input.dispatchMouseEvent",
        std::format(R"({{"type":"{}","x":{},"y":{},"button":"{}","buttons":{},"clickCount":{}{}}})", type, p.x, p.y,
                    button, buttons, clicks, t == "mouseWheel" ? std::format(R"(,"deltaX":{},"deltaY":{})", dx, dy) : ""));
  }

  static POINT screenOf(WebView* w, Point p) {
    HWND h = w->hWnd;
    POINT origin{0, 0};
    ClientToScreen(h, &origin);
    const double k = GetDpiForWindow(h) / 96.0;
    return {origin.x + static_cast<LONG>(std::lround(p.x * k)), origin.y + static_cast<LONG>(std::lround(p.y * k))};
  }

  static void foreground(HWND h) {
    if (GetForegroundWindow() == h) return;
    // a process may take the foreground only after input; a tap of Alt counts
    INPUT alt[2]{};
    alt[0].type = alt[1].type = INPUT_KEYBOARD;
    alt[0].ki.wVk = alt[1].ki.wVk = VK_MENU;
    alt[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, alt, sizeof(INPUT));
    SetForegroundWindow(h);
    std::this_thread::sleep_for(milliseconds(100));
  }

  static void native(WebView* w, Point p, DWORD flags = 0, int data = 0) {
    foreground(w->hWnd);
    POINT s = screenOf(w, p);
    SetCursorPos(s.x, s.y);
    std::this_thread::sleep_for(milliseconds(30));
    if (flags) {
      INPUT in{};
      in.type = INPUT_MOUSE;
      in.mi.dwFlags = flags;
      in.mi.mouseData = static_cast<DWORD>(data);
      SendInput(1, &in, sizeof(INPUT));
      std::this_thread::sleep_for(milliseconds(30));
    }
  }

  struct Key {
    std::string key, code, text;
    int vk;
  };

  static Key keyOf(const std::string& name) {
    static const std::map<std::string, Key> named = [] {
      std::map<std::string, Key> m = {
          {"enter", {"Enter", "Enter", "\r", VK_RETURN}},
          {"tab", {"Tab", "Tab", "", VK_TAB}},
          {"escape", {"Escape", "Escape", "", VK_ESCAPE}},
          {"esc", {"Escape", "Escape", "", VK_ESCAPE}},
          {"backspace", {"Backspace", "Backspace", "", VK_BACK}},
          {"delete", {"Delete", "Delete", "", VK_DELETE}},
          {"space", {" ", "Space", " ", VK_SPACE}},
          {"insert", {"Insert", "Insert", "", VK_INSERT}},
          {"arrowup", {"ArrowUp", "ArrowUp", "", VK_UP}},
          {"arrowdown", {"ArrowDown", "ArrowDown", "", VK_DOWN}},
          {"arrowleft", {"ArrowLeft", "ArrowLeft", "", VK_LEFT}},
          {"arrowright", {"ArrowRight", "ArrowRight", "", VK_RIGHT}},
          {"home", {"Home", "Home", "", VK_HOME}},
          {"end", {"End", "End", "", VK_END}},
          {"pageup", {"PageUp", "PageUp", "", VK_PRIOR}},
          {"pagedown", {"PageDown", "PageDown", "", VK_NEXT}},
          {"shift", {"Shift", "ShiftLeft", "", VK_SHIFT}},
          {"control", {"Control", "ControlLeft", "", VK_CONTROL}},
          {"ctrl", {"Control", "ControlLeft", "", VK_CONTROL}},
          {"alt", {"Alt", "AltLeft", "", VK_MENU}},
          {"meta", {"Meta", "MetaLeft", "", VK_LWIN}},
      };
      for (int i = 1; i <= 12; i++) m[std::format("f{}", i)] = {std::format("F{}", i), std::format("F{}", i), "", VK_F1 + i - 1};
      return m;
    }();
    if (name.size() > 1) {
      std::string lower = name;
      std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (auto it = named.find(lower); it != named.end()) return it->second;
    }
    if (name.size() == 1) {
      const unsigned char c = name[0];
      const char upper = static_cast<char>(std::toupper(c));
      std::string code = std::isalpha(c) ? std::string("Key") + upper : std::isdigit(c) ? "Digit" + name : "";
      int vk = std::isalnum(c) ? upper : (VkKeyScanA(static_cast<char>(c)) & 0xff);
      return {name, code, name, vk};
    }
    // one character beyond ASCII
    if (wide(name).size() == 1) return {name, "", name, 0};
    throw Error("unknown key " + name);
  }

  static int modifierBit(const Key& k) {
    return k.key == "Alt" ? 1 : k.key == "Control" ? 2 : k.key == "Meta" ? 4 : k.key == "Shift" ? 8 : 0;
  }

  static void keyEvent(WebView* w, const char* type, const Key& k, int modifiers, const std::string& text) {
    std::string extra = text.empty() ? "" : std::format(R"(,"text":{},"unmodifiedText":{})", quote(text), quote(text));
    cdp(w, "Input.dispatchKeyEvent",
        std::format(R"({{"type":"{}","key":{},"code":{},"windowsVirtualKeyCode":{},"nativeVirtualKeyCode":{},"modifiers":{}{}}})",
                    type, quote(k.key), quote(k.code), k.vk, k.vk, modifiers, extra));
  }

  // "Enter", "a", "Control+A", "Shift+Tab", "Control+Shift+ArrowLeft", "Control++"
  static void press(WebView* w, const std::string& combo) {
    Words parts;
    size_t start = 0;
    for (size_t i = 0; i < combo.size(); i++) {
      if (combo[i] == '+' && i > start) {
        parts.push_back(combo.substr(start, i - start));
        start = i + 1;
      }
    }
    parts.push_back(combo.substr(start));
    int modifiers = 0;
    std::vector<Key> held;
    for (size_t i = 0; i + 1 < parts.size(); i++) {
      Key k = keyOf(parts[i]);
      const int bit = modifierBit(k);
      if (!bit) throw Error(parts[i] + " is not a modifier");
      modifiers |= bit;
      keyEvent(w, "rawKeyDown", k, modifiers, "");
      held.push_back(k);
    }
    Key k = keyOf(parts.back());
    if ((modifiers & 8) && k.key.size() == 1) {
      k.key = k.text = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(k.key[0]))));
    }
    // with Control, Alt or Meta held a key types nothing: it is a shortcut
    const std::string text = (modifiers & 7) ? "" : k.text;
    keyEvent(w, text.empty() ? "rawKeyDown" : "keyDown", k, modifiers, text);
    keyEvent(w, "keyUp", k, modifiers, "");
    for (auto it = held.rbegin(); it != held.rend(); ++it) {
      modifiers &= ~modifierBit(*it);
      keyEvent(w, "keyUp", *it, modifiers, "");
    }
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Snapshot: the accessibility tree, each node shown with a uid that the input commands take

  struct AxNode {
    std::string role, name;
    std::vector<std::string> props, kids;
    int backend = 0;
    bool ignored = false;
  };

  struct AxTree {
    std::string root, session;
    std::unordered_map<std::string, AxNode> nodes;
  };

  // A frame's accessibility tree: by its id, or the top frame of `session` - the page's, or an
  // out-of-process frame's
  static AxTree axTree(WebView* w, const std::string& frameId, const std::string& session = "") {
    auto d = cdp(w, "Accessibility.getFullAXTree", frameId.empty() ? "{}" : std::format(R"({{"frameId":{}}})", quote(frameId)), 30000, session);
    AxTree t;
    t.session = session;
    const Value& nodes = path(d, {"nodes"});
    if (!nodes.IsArray()) return t;
    static const std::set<std::string> flags = {"focused", "disabled", "expanded", "selected", "required",
                                                "readonly", "modal", "multiselectable", "busy"};
    for (auto& n : nodes.GetArray()) {
      AxNode a;
      std::string id = str(n, {"nodeId"});
      a.ignored = flag(n, {"ignored"});
      a.role = str(n, {"role", "value"});
      a.name = str(n, {"name", "value"});
      a.backend = static_cast<int>(num(n, {"backendDOMNodeId"}));
      const Value& value = path(n, {"value", "value"});
      if (value.IsString() && value.GetStringLength()) a.props.push_back("value=" + quote(value.GetString()));
      else if (value.IsNumber()) a.props.push_back("value=" + fmt(value.GetDouble()));
      if (const Value* props = member(n, "properties"); props && props->IsArray()) {
        for (auto& p : props->GetArray()) {
          const std::string name = str(p, {"name"});
          const Value& v = path(p, {"value", "value"});
          if (flags.contains(name)) {
            if (v.IsBool() && v.GetBool()) a.props.push_back(name);
            else if (name == "expanded" && v.IsBool()) a.props.push_back("collapsed");
          } else if (name == "checked" || name == "pressed") {
            std::string s = v.IsString() ? v.GetString() : v.IsBool() ? (v.GetBool() ? "true" : "false") : "";
            if (s == "true") a.props.push_back(name);
            else if (s == "mixed") a.props.push_back(name + "=mixed");
          } else if (name == "level" && v.IsNumber()) {
            a.props.push_back("level=" + fmt(v.GetDouble()));
          } else if (name == "hasPopup" && v.IsString() && std::string_view(v.GetString()) != "false") {
            a.props.push_back(std::string("haspopup=") + v.GetString());
          } else if (name == "invalid" && v.IsString() && std::string_view(v.GetString()) != "false") {
            a.props.push_back("invalid");
          }
        }
      }
      if (const Value* kids = member(n, "childIds"); kids && kids->IsArray()) {
        for (auto& k : kids->GetArray()) {
          if (k.IsString()) a.kids.emplace_back(k.GetString());
        }
      }
      if (t.root.empty() && !member(n, "parentId")) t.root = id;
      t.nodes.emplace(std::move(id), std::move(a));
    }
    return t;
  }

  struct Snapshot {
    std::vector<AxTree> trees;
    std::map<std::pair<std::string, int>, size_t> frames;  // an <iframe>, by session and backend id -> its document's tree
    std::unordered_map<int, NodeRef> uids;
    std::string out;
    int count = 0;
  };

  static void print(Snapshot& s, const AxTree& t, const std::string& id, int depth, const std::string& parentName) {
    auto it = t.nodes.find(id);
    if (it == t.nodes.end()) return;
    const AxNode& n = it->second;
    if (n.role == "InlineTextBox") return;
    static const std::set<std::string> plain = {"generic", "none", "presentation", "LineBreak", "GenericContainer"};
    const bool show = !n.ignored && !(plain.contains(n.role) && n.name.empty()) &&
                      !(n.role == "StaticText" && (n.name == parentName || n.name.empty()));
    if (show) {
      const int uid = ++s.count;
      s.uids[uid] = {n.backend, t.session};
      const std::string name = n.name.size() > 300 ? n.name.substr(0, 300) + "..." : n.name;
      s.out += std::string(depth * 2, ' ') + std::format("[{}] {}", uid, n.role);
      if (!name.empty()) s.out += " " + quote(name);
      for (auto& p : n.props) s.out += " " + p;
      s.out += "\n";
    }
    for (auto& kid : n.kids) print(s, t, kid, show ? depth + 1 : depth, show ? n.name : parentName);
    if (auto f = s.frames.find({t.session, n.backend}); n.backend && f != s.frames.end()) {
      const AxTree& frame = s.trees[f->second];
      print(s, frame, frame.root, show ? depth + 1 : depth, "");
    }
  }

  static void childFrames(const Value& tree, std::vector<std::string>& ids) {
    if (const Value* kids = member(tree, "childFrames"); kids && kids->IsArray()) {
      for (auto& kid : kids->GetArray()) {
        ids.push_back(str(kid, {"frame", "id"}));
        childFrames(kid, ids);
      }
    }
  }

  // The page's tree with every frame's nested in place, under its <iframe>: same-process frames from the
  // page's session, out-of-process ones from their own, each with the frames in its process
  static std::string snapshot(WebView* w) {
    Snapshot s;
    std::vector<DevTools::Frame> remote;
    {
      DevTools& d = dt(w);
      std::lock_guard lock(d.mutex);
      remote = d.frames;
    }
    std::map<std::string, std::unordered_map<std::string, int>> owners;  // by session
    auto ownersIn = [&](const std::string& session) -> auto& {
      if (!owners.contains(session)) owners[session] = frameOwners(w, session);
      return owners[session];
    };
    // a session's top frame, then the frames in its process
    auto add = [&](const std::string& session, const DevTools::Frame* frame) {
      AxTree top = axTree(w, "", session);
      if (frame) {
        auto& in = ownersIn(frame->parent);
        auto owner = in.find(frame->targetId);
        if (owner == in.end()) return;  // gone meanwhile
        s.frames[{frame->parent, owner->second}] = s.trees.size();
      }
      s.trees.push_back(std::move(top));
      std::vector<std::string> ids;
      childFrames(path(cdp(w, "Page.getFrameTree", "{}", TIMEOUT_MS, session), {"frameTree"}), ids);
      for (auto& id : ids) {
        auto& in = ownersIn(session);
        auto owner = in.find(id);
        if (owner == in.end()) continue;
        try {
          AxTree t = axTree(w, id, session);
          s.frames[{session, owner->second}] = s.trees.size();
          s.trees.push_back(std::move(t));
        } catch (const Error&) {
        }
      }
    };
    add("", nullptr);
    for (auto& f : remote) {
      try {
        add(f.session, &f);
      } catch (const Error&) {
        // detached meanwhile
      }
    }
    print(s, s.trees[0], s.trees[0].root, 0, "");
    dt(w).uids = std::move(s.uids);
    return s.out.empty() ? "(empty)" : s.out;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Frames

  struct FrameInfo {
    std::string id, url, origin, session;
    int depth;
    bool remote;  // the top frame of an out-of-process session
  };

  // Every frame: the page's, those in its process, then each out-of-process frame with those in its
  static std::vector<FrameInfo> frames(WebView* w) {
    std::vector<FrameInfo> out;
    std::vector<DevTools::Frame> remote;
    {
      DevTools& d = dt(w);
      std::lock_guard lock(d.mutex);
      remote = d.frames;
    }
    auto depthOf = [&](auto& self, const std::string& session) -> int {
      if (session.empty()) return 0;
      for (auto& f : remote) {
        if (f.session == session) return 1 + self(self, f.parent);
      }
      return 1;
    };
    auto walk = [&](auto& self, const Value& tree, const std::string& session, int depth, bool top) -> void {
      const Value& f = path(tree, {"frame"});
      out.push_back({str(f, {"id"}), str(f, {"url"}), str(f, {"securityOrigin"}), session, depth, top && !session.empty()});
      if (const Value* kids = member(tree, "childFrames"); kids && kids->IsArray()) {
        for (auto& kid : kids->GetArray()) self(self, kid, session, depth + 1, false);
      }
    };
    walk(walk, path(cdp(w, "Page.getFrameTree"), {"frameTree"}), "", 0, true);
    for (auto& f : remote) {
      try {
        walk(walk, path(cdp(w, "Page.getFrameTree", "{}", TIMEOUT_MS, f.session), {"frameTree"}), f.session, depthOf(depthOf, f.session), true);
      } catch (const Error&) {
      }
    }
    return out;
  }

  static std::string listFrames(WebView* w) {
    auto all = frames(w);
    std::string out;
    for (size_t i = 0; i < all.size(); i++) {
      const auto& f = all[i];
      const bool crossOrigin = i > 0 && f.origin != all[0].origin;
      out += std::format("{}{} {}{}{}\n", std::string(f.depth * 2, ' '), i + 1, f.url, crossOrigin ? "  cross-origin" : "",
                         f.remote ? ", in a process of its own" : "");
    }
    return out;
  }

  // A frame, by its number in `frames` or a part of its URL: its page script context
  static Context contextOf(WebView* w, const std::string& which) {
    auto all = frames(w);
    const FrameInfo* f = nullptr;
    if (isInteger(which)) {
      const int n = std::stoi(which);
      if (n < 1 || n > static_cast<int>(all.size())) throw Error(std::format("no frame {} - frames lists them", which));
      f = &all[n - 1];
    } else {
      for (auto& candidate : all) {
        if (candidate.url.find(which) != std::string::npos) {
          f = &candidate;
          break;
        }
      }
      if (!f) throw Error("no frame's URL has " + which + " - frames lists them");
    }
    DevTools& d = dt(w);
    std::lock_guard lock(d.mutex);
    auto c = d.contexts.find(f->id);
    if (c == d.contexts.end()) throw Error("frame " + f->url + " has no script context yet");
    return {c->second.first, c->second.second};
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Screenshots

  static std::string shotPath(const Args& a) {
    namespace fs = std::filesystem;
    fs::path p = a.words.empty() ? fs::temp_directory_path() / std::format(L"vista-{}-{}.png", pipeName, ++screenshots)
                                 : fs::path(wide(a.words[0]));
    return utf8(fs::absolute(p).wstring());
  }

  static std::string writeShot(const std::string& file, const std::string& base64) {
    DWORD n = 0;
    if (!CryptStringToBinaryA(base64.data(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64, nullptr, &n, nullptr, nullptr)) {
      throw Error("unreadable screenshot");
    }
    std::vector<BYTE> png(n);
    CryptStringToBinaryA(base64.data(), static_cast<DWORD>(base64.size()), CRYPT_STRING_BASE64, png.data(), &n, nullptr, nullptr);
    FILE* f = _wfopen(wide(file).c_str(), L"wb");
    if (!f) throw Error("cannot write " + file);
    fwrite(png.data(), 1, png.size(), f);
    fclose(f);
    auto be = [&](size_t i) { return png.size() > i + 3 ? (png[i] << 24 | png[i + 1] << 16 | png[i + 2] << 8 | png[i + 3]) : 0; };
    return std::format("{} {}x{}", file, be(16), be(20));
  }

  // From the screen, so with what DevTools can't see: an unbounded popup's own window
  static std::string screenShot(WebView* w, const std::string& file) {
    HWND h = w->hWnd;
    foreground(h);
    RECT r{};
    GetClientRect(h, &r);
    MapWindowPoints(h, nullptr, reinterpret_cast<POINT*>(&r), 2);
    struct Owned {
      HWND owner;
      RECT* r;
    } owned{h, &r};
    EnumWindows(
        [](HWND win, LPARAM l) -> BOOL {
          auto* o = reinterpret_cast<Owned*>(l);
          RECT wr;
          if (GetWindow(win, GW_OWNER) == o->owner && IsWindowVisible(win) && GetWindowRect(win, &wr) &&
              wr.right - wr.left > 4 && wr.bottom - wr.top > 4) {
            UnionRect(o->r, o->r, &wr);
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&owned));
    std::this_thread::sleep_for(milliseconds(100));
    const int width = r.right - r.left, height = r.bottom - r.top;
    HDC screen = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, width, height, screen, r.left, r.top, SRCCOPY | CAPTUREBLT);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);

    HRESULT hr;
    {
      wil::com_ptr<IWICImagingFactory> factory;
      wil::com_ptr<IWICStream> stream;
      wil::com_ptr<IWICBitmapEncoder> encoder;
      wil::com_ptr<IWICBitmapFrameEncode> frame;
      wil::com_ptr<IWICBitmap> bitmap;
      hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
      // WriteSource converts to whatever format the encoder settles on
      if (SUCCEEDED(hr)) {
        hr = factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, width * 4, width * height * 4,
                                             static_cast<BYTE*>(bits), &bitmap);
      }
      if (SUCCEEDED(hr)) hr = factory->CreateStream(&stream);
      if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(wide(file).c_str(), GENERIC_WRITE);
      if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
      if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
      if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
      if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
      if (SUCCEEDED(hr)) hr = frame->WriteSource(bitmap.get(), nullptr);
      if (SUCCEEDED(hr)) hr = frame->Commit();
      if (SUCCEEDED(hr)) hr = encoder->Commit();
    }
    DeleteObject(bmp);
    if (FAILED(hr)) throw Error(std::format("cannot write {}: {:#x}", file, static_cast<unsigned>(hr)));
    return std::format("{} {}x{} (screen px, at {},{})", file, width, height, r.left, r.top);
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Commands

  // The page's size, in CSS px
  static void resize(WebView* w, int width, int height) {
    HWND h = w->hWnd;
    RECT outer{}, client{};
    GetWindowRect(h, &outer);
    GetClientRect(h, &client);
    const double k = GetDpiForWindow(h) / 96.0;
    SetWindowPos(h, nullptr, 0, 0, std::lround(width * k) + (outer.right - outer.left) - client.right,
                 std::lround(height * k) + (outer.bottom - outer.top) - client.bottom, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
  }

  static void awaitNavigation(WebView* w, int before, int timeoutMs) {
    DevTools& d = dt(w);
    const auto until = steady_clock::now() + milliseconds(timeoutMs);
    while (d.navigations == before) {
      if (w->closed) throw Error(std::format("window {} closed", w->id));
      throwIfBlocked(w);  // beforeunload
      if (steady_clock::now() > until) throw Error("the page did not load in time");
      std::this_thread::sleep_for(milliseconds(20));
    }
  }

  static std::string loaded(WebView* w) {
    std::string url = onUi(w, [w] {
      wil::unique_cotaskmem_string source;
      w->view->get_Source(&source);
      return utf8(source.get());
    });
    std::lock_guard lock(dt(w).mutex);
    return std::format("{}: {}", dt(w).lastNavigation, url);
  }

  static std::string windows() {
    std::string out;
    try {
      target(0);  // the default one, marked
    } catch (const Error&) {
    }
    for (auto* w : WebView::windows()) {
      if (w->closed) continue;
      std::string title = "(starting)", url;
      try {
        std::tie(title, url) = onUi(w, [w] {
          if (!w->view) throw Error("closed");
          wil::unique_cotaskmem_string t, u;
          w->view->get_DocumentTitle(&t);
          w->view->get_Source(&u);
          return std::pair{utf8(t.get()), utf8(u.get())};
        }, 1000);
      } catch (const Error&) {
      }
      std::string size;
      if (HWND h = w->hWnd) {
        RECT r{};
        GetClientRect(h, &r);
        const double k = GetDpiForWindow(h) / 96.0;
        size = std::format("{}x{}{}", std::lround(r.right / k), std::lround(r.bottom / k), IsWindowVisible(h) ? "" : " hidden");
      }
      out += std::format("{} {}  {}  {}  {}\n", w->id == current ? '*' : ' ', w->id, quote(title), url, size);
    }
    return out.empty() ? "no window is open" : out;
  }

  // The list, a line each - an Error's stack, in its text, shown by `console <#n>` - or one message in full
  static std::string console(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    if (!a.words.empty()) return message(w, integer(a.words[0].starts_with("#") ? a.words[0].substr(1) : a.words[0], "message"));
    std::lock_guard lock(d.mutex);
    std::string out;
    for (auto& m : d.console) {
      const size_t newline = m.text.find('\n');
      out += std::format("#{} {}{}\n", m.n, m.text.substr(0, newline),
                         newline == std::string::npos ? "" : std::format("  (... console #{})", m.n));
    }
    if (a.has("clear")) d.console.clear();
    return out.empty() ? "(no messages)" : out;
  }

  static std::string message(WebView* w, int n) {
    DevTools::Message m;
    {
      DevTools& d = dt(w);
      std::lock_guard lock(d.mutex);
      auto it = std::find_if(d.console.begin(), d.console.end(), [n](auto& m) { return m.n == n; });
      if (it == d.console.end()) throw Error(std::format("no message #{}", n));
      m = *it;
    }
    std::string out = std::format("#{} {}\n", m.n, m.text);
    if (!m.stack.empty()) out += "stack:\n" + m.stack;
    for (size_t i = 0; i < m.objects.size(); i++) {
      std::string shown;
      try {
        // as JSON, whole; what JSON can't hold (cycles, DOM nodes) as the page would string it
        auto r = cdp(w, "Runtime.callFunctionOn",
                     std::format(R"({{"objectId":{},"functionDeclaration":{},"returnByValue":true}})", quote(m.objects[i]),
                                 quote("function () { try { const s = JSON.stringify(this, (k, v) => typeof v === 'bigint' ? v + 'n' : v, 2);"
                                       " if (s !== undefined && s !== '{}') return s; } catch {} return String(this); }")));
        shown = str(r, {"result", "value"});
        if (shown.size() > 4000) shown = shown.substr(0, 4000) + std::format("\n... {} more characters", shown.size() - 4000);
      } catch (const Error&) {
        shown = "(gone - the page navigated or released it)";
      }
      out += std::format("object {}:\n{}\n", i + 1, shown);
    }
    return out;
  }

  static std::string network(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    std::lock_guard lock(d.mutex);
    const std::string filter = a.get("filter");
    std::string out;
    for (auto& [n, r] : d.network) {
      if (!filter.empty() && r.url.find(filter) == std::string::npos) continue;
      std::string status = !r.error.empty() ? r.error : r.status ? std::to_string(r.status) : r.done ? "-" : "pending";
      std::string size = r.size >= 0 ? std::format("{:.1f}kB", r.size / 1024) : "";
      out += std::format("#{} {} {} {} {} {} {}\n", n, r.method, status, r.type, r.mime, size, r.url);
    }
    if (a.has("clear")) d.network.clear();
    return out.empty() ? "(no requests)" : out;
  }

  static std::string request(WebView* w, const Args& a) {
    if (a.words.empty()) throw Error("usage: request <#n>");
    const std::string n = a.words[0].starts_with("#") ? a.words[0].substr(1) : a.words[0];
    const int wanted = integer(n, "request");
    Request r;
    {
      DevTools& d = dt(w);
      std::lock_guard lock(d.mutex);
      auto it = std::find_if(d.network.begin(), d.network.end(), [&](auto& e) { return e.first == wanted; });
      if (it == d.network.end()) throw Error(std::format("no request #{}", wanted));
      r = it->second;
    }
    std::string out = std::format("{} {}\nstatus: {}\ntype: {} {}\n", r.method, r.url,
                                  r.error.empty() ? std::to_string(r.status) : r.error, r.type, r.mime);
    try {
      auto body = cdp(w, "Network.getResponseBody", std::format(R"({{"requestId":{}}})", quote(r.id)), TIMEOUT_MS, r.session);
      const std::string text = str(body, {"body"});
      if (flag(body, {"base64Encoded"})) {
        out += std::format("body: {} bytes of base64\n", text.size());
      } else {
        const size_t max = a.has("full") ? std::string::npos : 4000;
        out += "\n" + (text.size() > max ? text.substr(0, max) + std::format("\n... {} more bytes (--full)", text.size() - max) : text);
      }
    } catch (const Error& e) {
      out += std::format("body: unavailable ({})\n", e.what());
    }
    return out;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Emulation: DevTools overrides, kept by the view's session across navigations

  static double number(const std::string& s, const char* what) {
    try {
      size_t n = 0;
      double d = std::stod(s, &n);
      if (n == s.size()) return d;
    } catch (...) {
    }
    throw Error(std::format("{}: not a number: {}", what, s));
  }

  static constexpr const char* EMULATE_USAGE = R"(usage:
emulate network offline|slow-3g|fast-3g|slow-4g|fast-4g|none   or  emulate network --latency ms --down kbps --up kbps
emulate cpu <slowdown>|none                 e.g. 4: four times slower
emulate geolocation <lat> <lon> [accuracy]|none
emulate media dark|light|reduce|print|screen|<feature>=<value> ...|none
emulate timezone <IANA id>|none             e.g. Asia/Tokyo
emulate locale <BCP 47>|none                e.g. de-DE
emulate viewport <w>x<h> [--dpr k] [--mobile]|none
emulate touch on|off
emulate useragent <string>|none
emulate permission <name> granted|denied|prompt   or  emulate permission none      e.g. notifications
emulate reset                               all of them off)";

  // A permission's state, overridden for every origin: what keeps WebView2 from prompting the user
  static void setPermission(WebView* w, const std::string& name, const std::string& setting) {
    DevTools& d = dt(w);
    cdp(w, "Browser.setPermission", std::format(R"({{"permission":{{"name":{}}},"setting":{}}})", quote(name), quote(setting)));
    d.permissions[name] = setting;
    std::string shown;
    for (auto& [n, s] : d.permissions) shown += (shown.empty() ? "" : ", ") + n + " " + s;
    d.emulation["permission"] = shown;
  }

  // One kind of override; `words` after the kind. Returns how it's shown, empty once off
  static std::string emulateOne(WebView* w, const std::string& kind, const Args& a) {
    DevTools& d = dt(w);
    const Words& v = a.words;
    const bool off = v.empty() ? false : v[0] == "none" || v[0] == "off";
    auto need = [&](size_t n) {
      if (v.size() < n) throw Error(EMULATE_USAGE);
    };
    if (kind == "network") {
      struct Preset {
        const char* name;
        double latency, down, up;  // ms, bytes/s - Chrome DevTools' presets
      };
      static const Preset presets[] = {
          {"slow-3g", 2000, 50000, 50000},
          {"fast-3g", 562.5, 180000, 84375},
          {"slow-4g", 562.5, 180000, 84375},
          {"fast-4g", 165, 1012500, 168750},
      };
      bool offline = false;
      double latency = 0, down = -1, up = -1;
      std::string shown;
      if (a.has("latency") || a.has("down") || a.has("up")) {
        latency = number(a.get("latency", "0"), "--latency");
        down = a.has("down") ? number(a.get("down"), "--down") * 1000 / 8 : -1;
        up = a.has("up") ? number(a.get("up"), "--up") * 1000 / 8 : -1;
        shown = std::format("latency {} ms, down {} kbps, up {} kbps", fmt(latency), a.get("down", "-"), a.get("up", "-"));
      } else {
        need(1);
        if (v[0] == "offline") {
          offline = true;
          shown = "offline";
        } else if (!off) {
          auto p = std::find_if(std::begin(presets), std::end(presets), [&](auto& p) { return v[0] == p.name; });
          if (p == std::end(presets)) throw Error("no network preset " + v[0] + " - offline, slow-3g, fast-3g, slow-4g, fast-4g, none");
          latency = p->latency, down = p->down, up = p->up;
          shown = v[0];
        }
      }
      cdp(w, "Network.emulateNetworkConditions",
          std::format(R"({{"offline":{},"latency":{},"downloadThroughput":{},"uploadThroughput":{}}})", offline, latency, down, up));
      return shown;
    }
    if (kind == "cpu") {
      need(1);
      const double rate = off ? 1 : number(v[0], "cpu");
      if (rate < 1) throw Error("cpu: a slowdown, 1 or more");
      cdp(w, "Emulation.setCPUThrottlingRate", std::format(R"({{"rate":{}}})", rate));
      return rate == 1 ? "" : std::format("{}x slower", fmt(rate));
    }
    if (kind == "geolocation") {
      need(1);
      if (off) {
        cdp(w, "Emulation.clearGeolocationOverride");
        return "";
      }
      need(2);
      const double lat = number(v[0], "latitude"), lon = number(v[1], "longitude");
      const double accuracy = v.size() > 2 ? number(v[2], "accuracy") : 100;
      cdp(w, "Emulation.setGeolocationOverride", std::format(R"({{"latitude":{},"longitude":{},"accuracy":{}}})", lat, lon, accuracy));
      // or WebView2 asks the user first, in a prompt DevTools input can't reach
      setPermission(w, "geolocation", "granted");
      return std::format("{}, {} (within {} m)", fmt(lat), fmt(lon), fmt(accuracy));
    }
    if (kind == "permission") {
      need(1);
      if (off) {
        cdp(w, "Browser.resetPermissions");
        d.permissions.clear();
        d.emulation.erase("permission");
        return "";
      }
      need(2);
      if (v[1] != "granted" && v[1] != "denied" && v[1] != "prompt") throw Error("emulate permission <name> granted|denied|prompt");
      setPermission(w, v[0], v[1]);
      return d.emulation["permission"];
    }
    if (kind == "media") {
      need(1);
      auto& f = d.mediaFeatures;
      if (off) {
        f.clear();
      } else {
        for (auto& word : v) {
          if (word == "dark" || word == "light") f["prefers-color-scheme"] = word;
          else if (word == "reduce") f["prefers-reduced-motion"] = "reduce";
          else if (word == "print" || word == "screen") f["media"] = word;
          else if (auto eq = word.find('='); eq != std::string::npos && eq > 0) f[word.substr(0, eq)] = word.substr(eq + 1);
          else throw Error("emulate media: dark, light, reduce, print, screen, or <feature>=<value> - not " + word);
        }
      }
      std::string features, shown;
      for (auto& [name, value] : f) {
        if (!shown.empty()) shown += ", ";
        shown += name == "media" ? value : name + ": " + value;
        if (name == "media") continue;
        features += std::format(R"({}{{"name":{},"value":{}}})", features.empty() ? "" : ",", quote(name), quote(value));
      }
      cdp(w, "Emulation.setEmulatedMedia",
          std::format(R"({{"media":{},"features":[{}]}})", quote(f.contains("media") ? f["media"] : ""), features));
      return shown;
    }
    if (kind == "timezone") {
      need(1);
      cdp(w, "Emulation.setTimezoneOverride", std::format(R"({{"timezoneId":{}}})", quote(off ? "" : v[0])));
      return off ? "" : v[0];
    }
    if (kind == "locale") {
      need(1);
      cdp(w, "Emulation.setLocaleOverride", off ? "{}" : std::format(R"({{"locale":{}}})", quote(v[0])));
      return off ? "" : v[0];
    }
    if (kind == "viewport") {
      need(1);
      if (off) {
        cdp(w, "Emulation.clearDeviceMetricsOverride");
        return "";
      }
      const auto x = v[0].find('x');
      if (x == std::string::npos) throw Error("emulate viewport <width>x<height> - CSS px, e.g. 390x844");
      const int width = integer(v[0].substr(0, x), "width"), height = integer(v[0].substr(x + 1), "height");
      const double dpr = a.has("dpr") ? number(a.get("dpr"), "--dpr") : 0;
      cdp(w, "Emulation.setDeviceMetricsOverride",
          std::format(R"({{"width":{},"height":{},"deviceScaleFactor":{},"mobile":{}}})", width, height, dpr, a.has("mobile")));
      return std::format("{}x{}{}{}", width, height, dpr ? std::format(" at {}x", fmt(dpr)) : "", a.has("mobile") ? " mobile" : "");
    }
    if (kind == "touch") {
      need(1);
      const bool on = v[0] == "on";
      if (!on && !off) throw Error("emulate touch on|off");
      cdp(w, "Emulation.setTouchEmulationEnabled", std::format(R"({{"enabled":{},"maxTouchPoints":1}})", on));
      return on ? "on" : "";
    }
    if (kind == "useragent") {
      need(1);
      const std::string ua = off ? "" : join(v, 0);
      cdp(w, "Emulation.setUserAgentOverride", std::format(R"({{"userAgent":{}}})", quote(ua)));
      return ua;
    }
    throw Error(EMULATE_USAGE);
  }

  static std::string emulate(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    if (!a.words.empty()) {
      const std::string kind = a.words[0];
      Args rest = a;
      rest.words.erase(rest.words.begin());
      if (kind == "reset") {
        Args none = a;
        none.words = {"none"};
        none.options.clear();
        Words kinds;  // a copy: turning one off may change another's entry
        for (auto& [k, shown] : d.emulation) kinds.push_back(k);
        for (auto& k : kinds) emulateOne(w, k, none);
        d.emulation.clear();
      } else {
        std::string shown = emulateOne(w, kind, rest);
        if (shown.empty()) d.emulation.erase(kind);
        else d.emulation[kind] = shown;
      }
    }
    if (d.emulation.empty()) return "no emulation";
    std::string out;
    for (auto& [kind, shown] : d.emulation) out += std::format("{}: {}\n", kind, shown);
    return out;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // The native window

  static std::string placement(WebView* w) {
    HWND h = w->hWnd;
    if (!h) throw Error(std::format("window {} has no native window yet", w->id));
    WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)};
    GetWindowPlacement(h, &wp);
    const RECT& r = wp.rcNormalPosition;
    const UINT dpi = GetDpiForWindow(h);
    MONITORINFOEXW m{};
    m.cbSize = sizeof(m);
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &m);
    const char* state = IsIconic(h) ? "minimized" : IsZoomed(h) ? "maximized" : "normal";
    return std::format("{} {},{} {}x{}{}{}\ndpi {} ({}%), on {}{}\n(physical px; x,y and the size are the normal placement's, as chrome.vista.placement's)",
                       state, r.left, r.top, r.right - r.left, r.bottom - r.top, IsWindowVisible(h) ? "" : " hidden",
                       GetForegroundWindow() == h ? " foreground" : "", dpi, dpi * 100 / 96, utf8(m.szDevice),
                       m.dwFlags & MONITORINFOF_PRIMARY ? " (primary)" : "");
  }

  static std::string monitors() {
    std::string out;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
          MONITORINFOEXW m{};
          m.cbSize = sizeof(m);
          GetMonitorInfoW(monitor, &m);
          UINT dpiX = 96, dpiY = 96;
          GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY);
          const RECT &r = m.rcMonitor, &wa = m.rcWork;
          *reinterpret_cast<std::string*>(data) += std::format(
              "{}{}  {},{} {}x{}  work area {},{} {}x{}  dpi {} ({}%)\n", utf8(m.szDevice), m.dwFlags & MONITORINFOF_PRIMARY ? " (primary)" : "",
              r.left, r.top, r.right - r.left, r.bottom - r.top, wa.left, wa.top, wa.right - wa.left, wa.bottom - wa.top, dpiX, dpiX * 100 / 96);
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    return out;
  }

  static constexpr const char* WINDOW_USAGE =
      "usage: window [minimize|maximize|restore|focus|monitors | move <x> <y> | place <x> <y> <width> <height> [--maximized]]";

  static std::string window(WebView* w, const Args& a) {
    if (a.words.empty()) return placement(w);
    const std::string what = a.words[0];
    if (what == "monitors") return monitors();
    if (what == "focus") {
      HWND h = w->hWnd;
      if (!h) throw Error(std::format("window {} has no native window yet", w->id));
      if (IsIconic(h)) onUi(w, [h] { ShowWindow(h, SW_RESTORE); });
      foreground(h);
      return placement(w);
    }
    if (what == "minimize" || what == "maximize" || what == "restore") {
      const int cmd = what == "minimize" ? SW_MINIMIZE : what == "maximize" ? SW_MAXIMIZE : SW_RESTORE;
      // as the page's chrome.vista.minimize() & co. do: the placement reaches the page from WM_SIZE
      onUi(w, [w, cmd] { ShowWindow(w->hWnd, cmd); });
      return placement(w);
    }
    if (what == "move" || what == "place") {
      const bool place = what == "place";
      if (a.words.size() < (place ? 5u : 3u)) throw Error(WINDOW_USAGE);
      Placement p = onUi(w, [w] {
        WINDOWPLACEMENT wp{sizeof(WINDOWPLACEMENT)};
        GetWindowPlacement(w->hWnd, &wp);
        const RECT& r = wp.rcNormalPosition;
        return Placement{r.left, r.top, r.right - r.left, r.bottom - r.top, IsZoomed(w->hWnd) != FALSE};
      });
      p.x = integer(a.words[1], "x");
      p.y = integer(a.words[2], "y");
      if (place) {
        p.width = integer(a.words[3], "width");
        p.height = integer(a.words[4], "height");
        p.maximized = a.has("maximized");
      }
      // as the page's chrome.vista.setPlacement() does, telling the page
      const bool applied = onUi(w, [w, p] {
        if (!w->applyPlacement(p)) return false;
        w->postPlacement();
        return true;
      });
      if (!applied) throw Error("that placement is on no monitor - window monitors lists them");
      return placement(w);
    }
    throw Error(WINDOW_USAGE);
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Downloads

  static std::string line(const DevTools::Download& d) {
    std::string size = d.total >= 0 ? std::format("{}/{} B", d.received, d.total) : std::format("{} B", d.received);
    return std::format("#{} {}{} {} {} {} -> {}", d.n, d.state, d.reason.empty() ? "" : " (" + d.reason + ")", size, d.mime, d.uri, d.path);
  }

  static std::string downloads(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    const std::string sub = a.words.empty() ? "" : a.words[0];
    if (sub == "to") {
      if (a.words.size() < 2) throw Error("usage: downloads to <folder>|default");
      std::wstring dir;
      if (a.words[1] != "default") {
        const std::filesystem::path p = wide(a.words[1]);
        if (!p.is_absolute()) throw Error(a.words[1] + ": not an absolute path (vistactl makes paths absolute)");
        std::error_code error;
        std::filesystem::create_directories(p, error);
        if (!std::filesystem::is_directory(p)) throw Error("cannot make the folder " + a.words[1]);
        dir = p.wstring();
      }
      std::lock_guard lock(d.mutex);
      d.downloadDir = dir;
      return dir.empty() ? "downloads go where WebView2 puts them, with its download flyout" : "downloads go to " + utf8(dir);
    }
    if (sub == "wait") {
      // the first download no wait has returned yet - one a click just started may not have begun
      const int timeout = a.number("timeout", 30000);
      const auto until = steady_clock::now() + milliseconds(timeout);
      for (;;) {
        {
          std::lock_guard lock(d.mutex);
          auto next = std::find_if(d.downloads.begin(), d.downloads.end(), [](auto& dl) { return !dl.waited; });
          if (next != d.downloads.end() && next->state != "in progress") {
            next->waited = true;
            if (next->state == "interrupted") throw Error(line(*next));
            return line(*next);
          }
          if (steady_clock::now() > until) {
            throw Error(next == d.downloads.end() ? std::format("no download started in {} ms", timeout) : "not finished in time: " + line(*next));
          }
        }
        std::this_thread::sleep_for(milliseconds(50));
      }
    }
    if (!sub.empty()) throw Error("usage: downloads [--clear] | downloads wait [--timeout ms] | downloads to <folder>|default");
    std::lock_guard lock(d.mutex);
    std::string out = d.downloadDir.empty() ? "" : "going to " + utf8(d.downloadDir) + "\n";
    for (auto& dl : d.downloads) out += line(dl) + "\n";
    if (a.has("clear")) d.downloads.clear();
    return out.empty() ? "(no downloads)" : out;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Events and traces

  static std::string listen(WebView* w, const Words& names) {
    DevTools* d = &dt(w);
    for (auto& name : names) {
      if (name.find('.') == std::string::npos) throw Error(name + ": not an event - Domain.event, e.g. Animation.animationStarted");
    }
    // the handlers run on the UI thread while the view lives, and the window's DevTools outlive the view
    onUi(w, [w, d, names] {
      if (!w->view) throw Error("window closed");
      for (auto& name : names) {
        if (d->listeners.contains(name)) continue;
        wil::com_ptr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
        if (FAILED(w->view->GetDevToolsProtocolEventReceiver(wide(name).c_str(), &receiver))) throw Error("cannot listen to " + name);
        EventRegistrationToken token;
        receiver->add_DevToolsProtocolEventReceived(
            Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
                [d, name](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args) -> HRESULT {
                  wil::unique_cotaskmem_string json;
                  if (SUCCEEDED(args->get_ParameterObjectAsJson(&json))) {
                    std::lock_guard lock(d->mutex);
                    d->events.push_back({++d->eventCount, name, utf8(json.get())});
                    if (d->events.size() > DevTools::MAX_EVENTS) d->events.pop_front();
                  }
                  return S_OK;
                }).Get(),
            &token);
        std::lock_guard lock(d->mutex);
        d->listeners[name] = {receiver, token};
      }
    });
    return "listening to " + join(names, 0, ", ") + " - enable its domain if it isn't: cdp <Domain>.enable";
  }

  // `names` empty: all of them
  static std::string unlisten(WebView* w, const Words& names) {
    DevTools* d = &dt(w);
    return onUi(w, [d, names] {
      std::lock_guard lock(d->mutex);
      Words stopped;
      for (auto it = d->listeners.begin(); it != d->listeners.end();) {
        if (names.empty() || std::find(names.begin(), names.end(), it->first) != names.end()) {
          it->second.receiver->remove_DevToolsProtocolEventReceived(it->second.token);
          stopped.push_back(it->first);
          it = d->listeners.erase(it);
        } else {
          ++it;
        }
      }
      return stopped.empty() ? std::string("not listening to any of them") : "stopped " + join(stopped, 0, ", ");
    });
  }

  static std::string events(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    std::lock_guard lock(d.mutex);
    Words names;
    for (auto& [name, l] : d.listeners) names.push_back(name);
    std::string out = names.empty() ? "listening to nothing - events listen <Domain.event> ...\n" : "listening to " + join(names, 0, ", ") + "\n";
    const std::string filter = a.get("filter");
    const size_t max = a.has("full") ? std::string::npos : 300;
    for (auto& e : d.events) {
      if (!filter.empty() && e.name.find(filter) == std::string::npos && e.json.find(filter) == std::string::npos) continue;
      out += std::format("#{} {} {}\n", e.n, e.name, e.json.size() > max ? e.json.substr(0, max) + "... (--full)" : e.json);
    }
    if (a.has("clear")) d.events.clear();
    return out;
  }

  // What Puppeteer's page.tracing records, plus loading (paint metrics)
  static constexpr const char* TRACE_CATEGORIES =
      "-*,devtools.timeline,v8.execute,disabled-by-default-devtools.timeline,disabled-by-default-devtools.timeline.frame,"
      "toplevel,blink.console,blink.user_timing,latencyInfo,loading,disabled-by-default-devtools.timeline.stack,"
      "disabled-by-default-v8.cpu_profiler";

  static std::string traceStart(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    {
      std::lock_guard lock(d.mutex);
      if (d.tracing) throw Error("a trace is running - trace stop [file]");
      d.tracing = true;
      d.trace.clear();
      d.traceEvents = 0;
    }
    d.traceComplete = false;
    std::string categories = a.get("categories", TRACE_CATEGORIES);
    if (a.has("screenshots")) categories += ",disabled-by-default-devtools.screenshot";
    std::string included, excluded;
    for (size_t at = 0; at <= categories.size();) {
      size_t comma = std::min(categories.find(',', at), categories.size());
      std::string c = categories.substr(at, comma - at);
      at = comma + 1;
      if (c.empty()) continue;
      std::string& list = c.starts_with('-') ? excluded : included;
      list += (list.empty() ? "" : ",") + quote(c.starts_with('-') ? c.substr(1) : c);
    }
    try {
      cdp(w, "Tracing.start",
          std::format(R"({{"transferMode":"ReportEvents","traceConfig":{{"includedCategories":[{}],"excludedCategories":[{}]}}}})",
                      included, excluded));
    } catch (...) {
      std::lock_guard lock(d.mutex);
      d.tracing = false;
      throw;
    }
    return "tracing - `trace stop [file]` ends it";
  }

  static std::string traceStop(WebView* w, const Args& a) {
    DevTools& d = dt(w);
    {
      std::lock_guard lock(d.mutex);
      if (!d.tracing) throw Error("no trace is running - trace start");
    }
    cdp(w, "Tracing.end");
    const auto until = steady_clock::now() + seconds(60);
    while (!d.traceComplete) {
      if (w->closed) throw Error(std::format("window {} closed", w->id));
      if (steady_clock::now() > until) throw Error("the trace did not complete in time");
      std::this_thread::sleep_for(milliseconds(20));
    }
    std::string body;
    size_t count;
    {
      std::lock_guard lock(d.mutex);
      body = std::move(d.trace);
      count = d.traceEvents;
      d.trace.clear();
      d.tracing = false;
    }
    namespace fs = std::filesystem;
    static int traces = 0;
    const fs::path p = fs::absolute(a.words.empty() ? fs::temp_directory_path() / std::format(L"vista-{}-trace-{}.json", pipeName, ++traces)
                                                    : fs::path(wide(a.words[0])));
    std::ofstream file(p, std::ios::binary);
    file << R"({"traceEvents":[)" << body << "]}";
    file.close();
    if (!file) throw Error("cannot write " + utf8(p.wstring()));
    return std::format("{}\n{} events, {:.1f} MB - open it in DevTools' Performance panel, or ui.perfetto.dev\n{}", utf8(p.wstring()),
                       count, (body.size() + 20) / 1048576.0, summarize("[" + body + "]"));
  }

  // What stands out in a trace: its span, the main threads' long tasks, paint metrics
  static std::string summarize(const std::string& events) {
    Document d;
    if (d.Parse(events.c_str()).HasParseError() || !d.IsArray()) return "(unreadable trace)";
    std::set<std::pair<double, double>> mainThreads;  // pid, tid of every CrRendererMain
    double first = 0, last = 0, navigationStart = 0;
    for (auto& e : d.GetArray()) {
      if (str(e, {"ph"}) == "M" && str(e, {"name"}) == "thread_name" && str(e, {"args", "name"}) == "CrRendererMain") {
        mainThreads.insert({num(e, {"pid"}), num(e, {"tid"})});
      }
      const double ts = num(e, {"ts"});
      if (ts <= 0) continue;
      if (!first || ts < first) first = ts;
      last = std::max(last, ts + num(e, {"dur"}));
      if (str(e, {"name"}) == "navigationStart") navigationStart = ts;
    }
    struct Task {
      double ts, dur;
    };
    std::vector<Task> tasks;
    double blocking = 0, fcp = 0, lcp = 0, cls = 0;
    for (auto& e : d.GetArray()) {
      const std::string name = str(e, {"name"});
      const double ts = num(e, {"ts"});
      if (name == "RunTask" && str(e, {"ph"}) == "X" && mainThreads.contains({num(e, {"pid"}), num(e, {"tid"})})) {
        const double dur = num(e, {"dur"});
        if (dur >= 50000) {
          tasks.push_back({ts, dur});
          blocking += dur - 50000;
        }
      } else if (navigationStart && ts >= navigationStart) {
        if (name == "firstContentfulPaint" && !fcp) fcp = ts;
        else if (name == "largestContentfulPaint::Candidate") lcp = ts;
        else if (name == "LayoutShift" && !flag(e, {"args", "data", "had_recent_input"})) cls += num(e, {"args", "data", "weighted_score_delta"});
      }
    }
    std::string out = std::format("span {:.0f} ms", (last - first) / 1000);
    if (fcp) out += std::format(", first contentful paint {:.0f} ms", (fcp - navigationStart) / 1000);
    if (lcp) out += std::format(", largest contentful paint {:.0f} ms", (lcp - navigationStart) / 1000);
    if (navigationStart) out += std::format(", layout shift {:.3f}", cls);
    out += std::format("\n{} long task{} (50 ms or more) on the pages' main threads, blocking {:.0f} ms", tasks.size(),
                       tasks.size() == 1 ? "" : "s", blocking / 1000);
    std::sort(tasks.begin(), tasks.end(), [](auto& x, auto& y) { return x.dur > y.dur; });
    for (size_t i = 0; i < tasks.size() && i < 5; i++) {
      out += std::format("\n  {:.0f} ms at {:.0f} ms", tasks[i].dur / 1000, (tasks[i].ts - first) / 1000);
    }
    return out;
  }

  ////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
  // Forms, the clipboard

  // A field's value, as a user would set it: typed into a text field (its text replaced), picked in a
  // <select>, clicked to the state asked for in a checkbox or radio button (true/on/yes/1 or not)
  static std::string fill(WebView* w, const std::string& target, const std::string& text) {
    auto d = callOn(w, nodeOf(w, target),
                    "function (el, text) {"
                    "  if (el.tagName === 'SELECT') {"
                    "    const o = [...el.options].find(o => o.label === text || o.value === text || o.textContent.trim() === text);"
                    "    if (!o) throw new Error('no option ' + text);"
                    "    el.value = o.value;"
                    "    el.dispatchEvent(new Event('input', {bubbles: true}));"
                    "    el.dispatchEvent(new Event('change', {bubbles: true}));"
                    "    return 'selected';"
                    "  }"
                    "  if (el.type === 'checkbox' || el.type === 'radio') {"
                    "    const want = /^(true|on|yes|1|checked)$/i.test(text);"
                    "    if (!want && !/^(false|off|no|0|unchecked)$/i.test(text)) throw new Error('a checkbox takes true or false, not ' + text);"
                    "    if (el.checked !== want) el.click();"
                    "    return el.checked ? 'checked' : 'unchecked';"
                    "  }"
                    "  el.focus();"
                    "  if (/^(INPUT|TEXTAREA)$/.test(el.tagName)) el.select();"
                    "  else if (el.isContentEditable) {"
                    "    const r = el.ownerDocument.createRange(); r.selectNodeContents(el);"
                    "    const s = el.ownerDocument.defaultView.getSelection(); s.removeAllRanges(); s.addRange(r);"
                    "  }"
                    "  return 'focused';"
                    "}",
                    std::format(R"({{"value":{}}})", quote(text)));
    const std::string done = str(d, {"result", "value"});
    if (done == "selected") return "selected " + text;
    if (done == "checked" || done == "unchecked") return done;
    if (text.empty()) press(w, "Delete");
    else cdp(w, "Input.insertText", std::format(R"({{"text":{}}})", quote(text)));
    return "filled";
  }

  // The system's clipboard - the user's, shared with every app
  static std::string clipboard(WebView* w, const Args& a) {
    const HWND h = w->hWnd;
    auto open = [h] {
      for (int i = 0; i < 40; i++) {
        if (OpenClipboard(h)) return;
        std::this_thread::sleep_for(milliseconds(25));
      }
      throw Error("the clipboard is busy");
    };
    if (a.words.empty()) {
      open();
      std::string text;
      HANDLE data = GetClipboardData(CF_UNICODETEXT);
      if (data) {
        if (auto* p = static_cast<const wchar_t*>(GlobalLock(data))) {
          text = utf8(p);
          GlobalUnlock(data);
        }
      }
      CloseClipboard();
      return data ? text : "(no text on the clipboard)";
    }
    if (a.words[0] != "set") throw Error("usage: clipboard | clipboard set <text>");
    const std::wstring text = wide(join(a.words, 1));
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) throw Error("out of memory");
    memcpy(GlobalLock(g), text.c_str(), bytes);
    GlobalUnlock(g);
    open();
    EmptyClipboard();
    const bool set = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
    CloseClipboard();
    if (!set) {
      GlobalFree(g);
      throw Error("cannot set the clipboard");
    }
    return "set";
  }

  // A RemoteObject as JS tests it
  static bool truthy(const Value& r) {
    const std::string type = str(r, {"type"});
    if (type == "undefined") return false;
    if (type == "object") return str(r, {"subtype"}) != "null";
    if (auto u = str(r, {"unserializableValue"}); !u.empty()) return u != "NaN" && u != "-0" && u != "0n";
    if (const Value* v = member(r, "value")) {
      if (v->IsBool()) return v->GetBool();
      if (v->IsNumber()) return v->GetDouble() != 0;
      if (v->IsString()) return v->GetStringLength() > 0;
      if (v->IsNull()) return false;
    }
    return true;
  }

  // Until no request is pending and none has started or ended for `quietMs` - counted from the wait's
  // start at the earliest, so that what a click just set off has time to start. EventSources and
  // WebSockets stay open, so they don't count
  static std::string waitIdle(WebView* w, int quietMs, int timeoutMs) {
    DevTools& d = dt(w);
    const auto start = steady_clock::now();
    const auto until = start + milliseconds(timeoutMs);
    for (;;) {
      int pending = 0;
      std::string example;
      steady_clock::duration quiet;
      {
        std::lock_guard lock(d.mutex);
        for (auto& [n, r] : d.network) {
          if (r.done || !r.error.empty() || r.type == "EventSource" || r.type == "WebSocket") continue;
          if (pending++ == 0) example = std::format("#{} {}", n, r.url);
        }
        quiet = steady_clock::now() - std::max(d.lastRequest, start);
      }
      if (pending == 0 && quiet >= milliseconds(quietMs)) return "idle";
      if (steady_clock::now() > until) {
        throw Error(pending ? std::format("{} request{} still pending after {} ms, {}", pending, pending > 1 ? "s" : "", timeoutMs, example)
                            : std::format("requests kept coming for {} ms", timeoutMs));
      }
      std::this_thread::sleep_for(milliseconds(50));
    }
  }

  static std::string run(const Words& words);
  static std::string dispatch(const Words& words);

  static constexpr const char* HELP = R"(vista REPL - a command goes to the selected window, or to window N with a leading @N

windows                          the windows; * marks the selected one
select <N>                       commands go to window N from now on
open [url] [--width W --height H]  a new window, selected once its page has loaded
close                            closes the window, without asking the page
quit                             closes every window
navigate <url> | back | forward | reload    and waits for the page to load

eval [--on <el>] <code>          script in the page, as the DevTools console runs it (top-level await,
                                 user activation); prints the result as JSON. With --on, <code> is a
                                 function, called with the element; with --frame <n|url part>, in that frame
snapshot                         the accessibility tree, with a [uid] per node: what <el> takes. Every
                                 frame's nested in place, cross-origin and out-of-process ones included
frames                           the frames, numbered: what --frame takes
click <el> [--double] [--right]  hover <el>   scroll <el> <dy> [dx]   drag <el> <el>
fill <el> <text>                 replaces a field's text, picks a <select>'s option, or checks a checkbox
                                 or radio button (true/false)
form <el> <value> [<el> <value> ...]   fills several fields
clipboard                        the system clipboard's text;  clipboard set <text>  (the user's clipboard)
ime <text>                       composes text, as an input method does (compositionstart/update)
ime commit [text] | ime cancel   ends the composition, inserting the text, or not
upload <el> <file> [file...]     sets the files of an <input type=file>
type <text>                      inserts text where the focus is
press <key> [count]              Enter, Tab, Escape, ArrowDown, a, Control+A, Shift+Tab, ...
wait [--gone] [--timeout ms] <text>   until the text is in the page (or gone from it), iframes included
wait [--gone] --selector <css>   until an element matching it is visible (or none is)
wait [--gone] --js <expression>  until the expression is truthy (or falsy); --frame <f> evaluates it there
wait --idle [--quiet ms]         until no request is pending, nor started or ended for 500 ms
dialog [accept [text] | dismiss] the alert, confirm, prompt or beforeunload dialog the page is blocked
                                 on - other commands on the page fail while one is open
screenshot [file] [--full] [--on <el>] [--screen]
                                 a PNG (by default in %TEMP%); --screen takes the screen's pixels, with
                                 the unbounded popups DevTools can't see
console [--clear]                console messages, exceptions and navigations, by number
console <#n>                     one in full: its stack (async parts too) and its objects, as JSON
network [--filter s] [--clear]   the requests;  request <#n> [--full]  one, with its response body
downloads [--clear]              the downloads: state, bytes, file;  downloads wait [--timeout ms]  for the last
downloads to <folder>|default    where the next ones go, without WebView2's flyout
resize <width> <height>          the page's size, in CSS px
window                           the native window: placement, state, DPI, monitor
window minimize|maximize|restore|focus    window monitors
window move <x> <y>              window place <x> <y> <w> <h> [--maximized]   (physical px, as chrome.vista's)
emulate                          the overrides in force;  emulate reset  turns them all off
emulate network offline|slow-3g|fast-3g|slow-4g|fast-4g|none   (or --latency ms --down kbps --up kbps)
emulate cpu <slowdown>|none      emulate geolocation <lat> <lon> [accuracy]|none
emulate media dark|light|reduce|print|screen|<feature>=<value> ...|none
emulate timezone <id>|none       emulate locale <id>|none     emulate useragent <string>|none
emulate viewport <w>x<h> [--dpr k] [--mobile]|none            emulate touch on|off
emulate permission <name> granted|denied|prompt|none   e.g. notifications: no WebView2 prompt
cdp <Domain.method> [json]       any DevTools protocol method
events listen <Domain.event> ... buffers those events (the last 1000); enable their domain with cdp
events [--filter s] [--full] [--clear]   the buffered events;  events stop [<Domain.event> ...]
trace start [--categories c,-d] [--screenshots]   records a performance trace
trace stop [file]                writes it (by default in %TEMP%) and summarizes it: long tasks, paints
sleep [ms]

<el> is a uid from the last snapshot, a CSS selector (also looked up in same-origin iframes), or x,y in
CSS px of the viewport. Input goes through DevTools - it reaches an unbounded popup too, even past the
window's edge. With --native, click, hover, scroll and drag send real mouse input to that point on
screen instead, bringing the window to the front: for what only the OS sees (activation, hover on
another window, drag and drop between windows).)";
};

std::string REPL::W::run(const Words& words) {
  // A command that opens a dialog - a click on a button calling confirm() - did what it was asked: the
  // page is blocked from then on, which it reports, but it didn't fail. On a dialog already open, it did
  std::set<int> blocked;
  for (auto* w : WebView::windows()) {
    if (dialogOf(w)) blocked.insert(w->id);
  }
  try {
    return dispatch(words);
  } catch (const Blocked& b) {
    if (blocked.contains(b.window)) throw;
    return std::format("done - and the page opened {}; it's blocked until `dialog accept [text]` or `dialog dismiss`", b.dialog);
  }
}

std::string REPL::W::dispatch(const Words& words) {
  if (words.empty()) throw Error("no command - try help");
  size_t i = 0;
  int id = 0;
  if (words[0].starts_with("@")) {
    id = integer(words[0].substr(1), "window");
    if (++i >= words.size()) throw Error("no command after " + words[0]);
  }
  const std::string cmd = words[i];
  const size_t from = i + 1;
  // most commands take options anywhere among their words
  auto args = [&](std::set<std::string> withValue = {}) { return Args(words, from, std::move(withValue)); };
  // those taking text (script, JSON, a key) only before it, so that "--" in the text stays text
  auto textArgs = [&](std::set<std::string> withValue = {}) {
    size_t at = from;
    Words lead(words.begin(), words.begin() + static_cast<long>(from));
    while (at < words.size() && words[at].starts_with("--") && words[at].size() > 2) {
      lead.push_back(words[at]);
      if (withValue.contains(words[at].substr(2)) && at + 1 < words.size()) lead.push_back(words[++at]);
      at++;
    }
    Args a(lead, from, std::move(withValue));
    a.words.assign(words.begin() + static_cast<long>(at), words.end());
    return a;
  };

  if (cmd == "help") return HELP;
  if (cmd == "windows" || cmd == "ls") return windows();
  if (cmd == "quit") {
    WebView::quitAll();
    return "closing every window";
  }
  if (cmd == "sleep") {
    auto a = args();
    std::this_thread::sleep_for(milliseconds(a.words.empty() ? 1000 : integer(a.words[0], "ms")));
    return "ok";
  }
  if (cmd == "select") {
    auto a = args();
    if (a.words.empty()) throw Error("usage: select <window>");
    current = target(integer(a.words[0], "window"))->id;
    return windows();
  }
  if (cmd == "open") {
    auto a = args({"width", "height"});
    WebView* opener = nullptr;
    try {
      opener = target(id);
    } catch (const Error&) {
    }
    const std::string url = a.words.empty() ? "about:blank" : a.words[0];
    // Options take the window's size in physical px; roughly, until resized once it exists
    const double k = (opener && opener->hWnd ? GetDpiForWindow(opener->hWnd) : GetDpiForSystem()) / 96.0;
    const int width = a.number("width", 900), height = a.number("height", 700);
    auto window = std::make_unique<WebView>(Options{
        .width = static_cast<int>(std::lround(width * k)),
        .height = static_cast<int>(std::lround(height * k)),
        .webRoot = opener ? opener->opts.webRoot : L"web",
    });
    WebView* w = window.get();
    w->navigateTo(wide(url));
    WebView::adopt(std::move(window));
    current = w->id;
    awaitNavigation(w, 0, 30000);
    resize(w, width, height);
    return std::format("window {} - {}", w->id, loaded(w));
  }

  WebView* w = target(id);

  if (cmd == "close") {
    w->forceClose = true;
    if (HWND h = w->hWnd) PostMessageW(h, WM_CLOSE, 0, 0);
    return std::format("closing window {}", w->id);
  }
  if (cmd == "navigate" || cmd == "goto") {
    auto a = args({"timeout"});
    if (a.words.empty()) throw Error("usage: navigate <url>");
    const int before = dt(w).navigations;
    const std::wstring url = wide(a.words[0]);
    onUi(w, [w, url] { w->view->Navigate(url.c_str()); });
    awaitNavigation(w, before, a.number("timeout", 30000));
    return loaded(w);
  }
  if (cmd == "back" || cmd == "forward" || cmd == "reload") {
    auto a = args({"timeout"});
    const int before = dt(w).navigations;
    onUi(w, [w, cmd] {
      if (cmd == "back") w->view->GoBack();
      else if (cmd == "forward") w->view->GoForward();
      else w->view->Reload();
    });
    awaitNavigation(w, before, a.number("timeout", 30000));
    return loaded(w);
  }
  if (cmd == "eval" || cmd == "js") {
    auto a = textArgs({"on", "timeout", "frame"});
    const std::string code = join(a.words, 0);
    if (code.empty()) throw Error("usage: eval [--on <element> | --frame <frame>] <code>");
    if (a.has("on")) return show(path(callOn(w, nodeOf(w, a.get("on")), code), {"result"}));
    const auto in = a.has("frame") ? std::optional(contextOf(w, a.get("frame"))) : std::nullopt;
    return show(path(evaluate(w, code, true, a.number("timeout", TIMEOUT_MS), in ? &*in : nullptr), {"result"}));
  }
  if (cmd == "snapshot" || cmd == "snap") return snapshot(w);
  if (cmd == "frames") return listFrames(w);
  if (cmd == "click") {
    auto a = args();
    if (a.words.empty()) throw Error("usage: click <element> [--double] [--right] [--native]");
    const Point p = pointOf(w, a.words[0]);
    const bool right = a.has("right");
    const int clicks = a.has("double") ? 2 : 1;
    if (a.has("native")) {
      native(w, p);
      for (int c = 0; c < clicks; c++) {
        native(w, p, right ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN);
        native(w, p, right ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP);
      }
    } else {
      const char* button = right ? "right" : "left";
      mouse(w, "mouseMoved", p);
      for (int c = 1; c <= clicks; c++) {
        mouse(w, "mousePressed", p, button, c);
        mouse(w, "mouseReleased", p, button, c);
      }
    }
    return std::format("clicked at {},{}", fmt(p.x), fmt(p.y));
  }
  if (cmd == "hover") {
    auto a = args();
    if (a.words.empty()) throw Error("usage: hover <element> [--native]");
    const Point p = pointOf(w, a.words[0]);
    if (a.has("native")) native(w, p);
    else mouse(w, "mouseMoved", p);
    return std::format("hovering at {},{}", fmt(p.x), fmt(p.y));
  }
  if (cmd == "scroll") {
    auto a = args();
    if (a.words.size() < 2) throw Error("usage: scroll <element> <dy> [dx] [--native]");
    const Point p = pointOf(w, a.words[0]);
    double dy = 0, dx = 0;
    try {
      dy = std::stod(a.words[1]);
      dx = a.words.size() > 2 ? std::stod(a.words[2]) : 0;
    } catch (...) {
      throw Error("usage: scroll <element> <dy> [dx]   (CSS px, down is positive)");
    }
    if (a.has("native")) {
      // a notch is 120 and scrolls about 100 CSS px; a wheel turned down is negative
      native(w, p, MOUSEEVENTF_WHEEL, static_cast<int>(-dy * 120 / 100));
    } else {
      mouse(w, "mouseWheel", p, "none", 0, dx, dy);
    }
    return std::format("scrolled at {},{}", fmt(p.x), fmt(p.y));
  }
  if (cmd == "drag") {
    auto a = args();
    if (a.words.size() < 2) throw Error("usage: drag <from> <to> [--native]");
    const Point p = pointOf(w, a.words[0]), q = pointOf(w, a.words[1]);
    constexpr int STEPS = 10;
    auto step = [&](int s) { return Point{p.x + (q.x - p.x) * s / STEPS, p.y + (q.y - p.y) * s / STEPS}; };
    if (a.has("native")) {
      native(w, p);
      native(w, p, MOUSEEVENTF_LEFTDOWN);
      // a few px first, as a hand moves: a drag whose first move already leaves the window never
      // starts (the drop then goes nowhere), and a step can be a third of the screen
      if (const double d = std::hypot(q.x - p.x, q.y - p.y); d > 0) {
        const double k = std::min(1.0, 8 / d);
        native(w, {p.x + (q.x - p.x) * k, p.y + (q.y - p.y) * k}, MOUSEEVENTF_MOVE);
        std::this_thread::sleep_for(milliseconds(100));
      }
      for (int s = 1; s <= STEPS; s++) native(w, step(s), MOUSEEVENTF_MOVE);
      native(w, q, MOUSEEVENTF_LEFTUP);
    } else {
      mouse(w, "mouseMoved", p);
      mouse(w, "mousePressed", p, "left", 1);
      for (int s = 1; s <= STEPS; s++) mouse(w, "mouseMoved", step(s), "left");
      mouse(w, "mouseReleased", q, "left", 1);
    }
    return std::format("dragged from {},{} to {},{}", fmt(p.x), fmt(p.y), fmt(q.x), fmt(q.y));
  }
  if (cmd == "fill") {
    auto a = textArgs();
    if (a.words.empty()) throw Error("usage: fill <element> <text>");
    return fill(w, a.words[0], join(a.words, 1));
  }
  if (cmd == "form") {
    auto a = args();
    if (a.words.empty() || a.words.size() % 2) throw Error("usage: form <element> <value> [<element> <value> ...]");
    std::string out;
    for (size_t i = 0; i < a.words.size(); i += 2) out += std::format("{}: {}\n", a.words[i], fill(w, a.words[i], a.words[i + 1]));
    return out;
  }
  if (cmd == "clipboard") return clipboard(w, textArgs());
  if (cmd == "ime") {
    auto a = textArgs();
    if (a.words.empty()) throw Error("usage: ime <text> | ime commit [text] | ime cancel");
    DevTools& d = dt(w);
    if (a.words[0] == "commit") {
      const std::string text = a.words.size() > 1 ? join(a.words, 1) : d.composition;
      if (text.empty()) throw Error("nothing is being composed - ime <text> first, or ime commit <text>");
      cdp(w, "Input.insertText", std::format(R"({{"text":{}}})", quote(text)));
      d.composition.clear();
      return "committed " + quote(text);
    }
    if (a.words[0] == "cancel") {
      cdp(w, "Input.imeSetComposition", R"({"text":"","selectionStart":0,"selectionEnd":0})");
      d.composition.clear();
      return "cancelled";
    }
    const std::string text = join(a.words, 0);
    const size_t length = wide(text).size();  // UTF-16 units, as the selection counts them
    cdp(w, "Input.imeSetComposition", std::format(R"({{"text":{},"selectionStart":{},"selectionEnd":{}}})", quote(text), length, length));
    d.composition = text;
    return "composing " + quote(text) + " - ime commit, or ime cancel";
  }
  if (cmd == "type") {
    auto a = textArgs();
    cdp(w, "Input.insertText", std::format(R"({{"text":{}}})", quote(join(a.words, 0))));
    return "typed";
  }
  if (cmd == "press" || cmd == "key") {
    auto a = args();
    if (a.words.empty()) throw Error("usage: press <key> [count]   e.g. Enter, Control+A, Shift+Tab");
    const int count = a.words.size() > 1 ? integer(a.words[1], "count") : 1;
    for (int c = 0; c < count; c++) press(w, a.words[0]);
    return "pressed " + a.words[0];
  }
  if (cmd == "screenshot" || cmd == "shot") {
    auto a = args({"on"});
    const std::string file = shotPath(a);
    if (a.has("screen")) return screenShot(w, file);
    std::string params = R"({"format":"png"})";
    if (a.has("on") || a.has("full")) {
      auto metrics = cdp(w, "Page.getLayoutMetrics");
      const double pageX = num(metrics, {"cssVisualViewport", "pageX"}), pageY = num(metrics, {"cssVisualViewport", "pageY"});
      Box b{0, 0, num(metrics, {"cssContentSize", "width"}), num(metrics, {"cssContentSize", "height"})};
      if (a.has("on")) {
        b = boxOf(w, nodeOf(w, a.get("on")), a.get("on"));
        b = {b.left + pageX, b.top + pageY, b.right + pageX, b.bottom + pageY};
      }
      params = std::format(R"({{"format":"png","captureBeyondViewport":{},"clip":{{"x":{},"y":{},"width":{},"height":{},"scale":1}}}})",
                           a.has("full"), b.left, b.top, b.right - b.left, b.bottom - b.top);
    }
    auto d = cdp(w, "Page.captureScreenshot", params, 30000);
    return writeShot(file, str(d, {"data"}));
  }
  if (cmd == "console") return console(w, args());
  if (cmd == "network") return network(w, args({"filter"}));
  if (cmd == "request") return request(w, args());
  if (cmd == "wait") {
    auto a = textArgs({"timeout", "selector", "quiet", "frame"});
    const bool gone = a.has("gone");
    const auto in = a.has("frame") ? std::optional(contextOf(w, a.get("frame"))) : std::nullopt;
    const int timeout = a.number("timeout", 10000);
    const auto until = steady_clock::now() + milliseconds(timeout);
    if (a.has("idle")) return waitIdle(w, a.number("quiet", 500), timeout);

    // what to look for, as an expression evaluated in the page until it's truthy (or falsy, --gone)
    std::string probe, what;
    const std::string text = join(a.words, 0);
    if (a.has("selector")) {
      what = "an element matching " + a.get("selector");
      probe = "(() => { const sel = " + quote(a.get("selector")) + ";"
              " const has = doc => [...doc.querySelectorAll(sel)].some(el => el.checkVisibility()) ||"
              "   [...doc.querySelectorAll('iframe, frame')].some(f => { try { return !!f.contentDocument && has(f.contentDocument); } catch { return false; } });"
              " return has(document); })()";
    } else if (a.has("js")) {
      if (text.empty()) throw Error("usage: wait --js <expression>");
      what = text;
      probe = text;
    } else {
      if (text.empty()) throw Error("usage: wait [--gone] [--timeout ms] <text> | --selector <css> | --js <expression> | --idle");
      what = quote(text);
      probe = "(() => { const t = " + quote(text) + ";"
              " const has = doc => (doc.body?.innerText ?? '').includes(t) ||"
              "   [...doc.querySelectorAll('iframe, frame')].some(f => { try { return !!f.contentDocument && has(f.contentDocument); } catch { return false; } });"
              " return has(document); })()";
    }
    std::string failure;
    for (;;) {
      try {
        const bool found = truthy(path(evaluate(w, probe, false, TIMEOUT_MS, in ? &*in : nullptr), {"result"}));
        failure.clear();
        if (found != gone) return gone ? "gone" : "found";
      } catch (const Error& e) {
        // neither found nor gone: between two pages there is no context to evaluate in for a moment, and
        // an expression may throw until what it reads exists. A bad selector won't get better
        if (std::string_view(e.what()).find("is not a valid selector") != std::string_view::npos) throw;
        failure = e.what();
      }
      if (steady_clock::now() > until) {
        throw Error(std::format("{} {} after {} ms{}", what, gone ? "is still there" : "not found", timeout,
                                failure.empty() ? "" : " - last error: " + failure));
      }
      std::this_thread::sleep_for(milliseconds(100));
    }
  }
  if (cmd == "dialog") {
    auto a = textArgs();
    auto d = dialogOf(w);
    if (a.words.empty()) {
      if (!d) return "no dialog is open";
      return std::format("{} {}{}", d->type, quote(d->message), d->type == "prompt" ? " - default " + quote(d->defaultPrompt) : "");
    }
    const std::string answer = a.words[0];
    if (answer != "accept" && answer != "dismiss") throw Error("usage: dialog [accept [text] | dismiss]");
    if (!d) throw Error("no dialog is open");
    // a prompt accepted with no text answers its default, as its OK button would
    const std::string text = a.words.size() > 1 ? join(a.words, 1) : d->defaultPrompt;
    cdp(w, "Page.handleJavaScriptDialog", std::format(R"({{"accept":{},"promptText":{}}})", answer == "accept", quote(text)),
        TIMEOUT_MS, d->session);
    {
      // before Page.javascriptDialogClosed arrives, so that the next command doesn't find it open
      std::lock_guard lock(dt(w).mutex);
      dt(w).dialog.reset();
    }
    return std::format("{} the {}", answer == "accept" ? "accepted" : "dismissed", d->type);
  }
  if (cmd == "upload") {
    auto a = args();
    if (a.words.size() < 2) throw Error("usage: upload <element> <file> [file...]");
    std::string files;
    for (size_t i = 1; i < a.words.size(); i++) {
      const std::filesystem::path p = wide(a.words[i]);
      if (!p.is_absolute()) throw Error(a.words[i] + ": not an absolute path (vistactl makes paths absolute)");
      if (!std::filesystem::is_regular_file(p)) throw Error("no file " + a.words[i]);
      files += (files.empty() ? "" : ",") + quote(a.words[i]);
    }
    const NodeRef input = nodeOf(w, a.words[0]);
    cdp(w, "DOM.setFileInputFiles", std::format(R"({{"files":[{}],"backendNodeId":{}}})", files, input.backend), TIMEOUT_MS, input.session);
    return std::format("{} file{} set", a.words.size() - 1, a.words.size() > 2 ? "s" : "");
  }
  if (cmd == "resize") {
    auto a = args();
    if (a.words.size() < 2) throw Error("usage: resize <width> <height>   (CSS px of the page)");
    resize(w, integer(a.words[0], "width"), integer(a.words[1], "height"));
    return windows();
  }
  if (cmd == "emulate") return emulate(w, args({"latency", "down", "up", "dpr"}));
  if (cmd == "window") return window(w, args());
  if (cmd == "downloads") return downloads(w, args({"timeout"}));
  if (cmd == "events") {
    auto a = args({"filter"});
    if (!a.words.empty() && a.words[0] == "listen") {
      if (a.words.size() < 2) throw Error("usage: events listen <Domain.event> [...]");
      return listen(w, Words(a.words.begin() + 1, a.words.end()));
    }
    if (!a.words.empty() && a.words[0] == "stop") return unlisten(w, Words(a.words.begin() + 1, a.words.end()));
    if (!a.words.empty()) throw Error("usage: events [--filter s] [--full] [--clear] | events listen <Domain.event> ... | events stop [...]");
    return events(w, a);
  }
  if (cmd == "trace") {
    auto a = args({"categories"});
    const std::string sub = a.words.empty() ? "" : a.words[0];
    if (!a.words.empty()) a.words.erase(a.words.begin());
    if (sub == "start") return traceStart(w, a);
    if (sub == "stop") return traceStop(w, a);
    throw Error("usage: trace start [--categories c,-d,...] [--screenshots] | trace stop [file]");
  }
  if (cmd == "cdp") {
    auto a = textArgs({"timeout"});
    if (a.words.empty()) throw Error("usage: cdp <Domain.method> [params as JSON]");
    const std::string params = a.words.size() > 1 ? join(a.words, 1) : "{}";
    return serialize(cdp(w, a.words[0], params, a.number("timeout", TIMEOUT_MS)), true);
  }
  throw Error("unknown command " + cmd + " - try help");
}

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// The pipe
//
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

namespace {

std::string respond(bool ok, const std::string& text) {
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writer.StartObject();
  writer.Key("ok");
  writer.Bool(ok);
  writer.Key("text");
  writer.String(text.c_str(), static_cast<rapidjson::SizeType>(text.size()));
  writer.EndObject();
  return {buffer.GetString(), buffer.GetSize()};
}

std::string handle(const std::string& message) {
  Document request;
  if (request.Parse(message.c_str()).HasParseError() || !request.IsArray()) {
    return respond(false, "a request is a JSON array of strings");
  }
  Words words;
  for (auto& w : request.GetArray()) {
    if (!w.IsString()) return respond(false, "a request is a JSON array of strings");
    words.emplace_back(w.GetString(), w.GetStringLength());
  }
  std::lock_guard lock(commandMutex);
  try {
    return respond(true, REPL::W::run(words));
  } catch (const std::exception& e) {
    return respond(false, e.what());
  }
}

void serve(HANDLE pipe) {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  for (bool open = true; open;) {
    std::string message;
    char buffer[4096];
    for (;;) {
      DWORD read = 0;
      if (ReadFile(pipe, buffer, sizeof buffer, &read, nullptr)) {
        message.append(buffer, read);
        break;
      }
      if (GetLastError() != ERROR_MORE_DATA) {
        open = false;
        break;
      }
      message.append(buffer, read);
    }
    if (!open) break;
    const std::string reply = handle(message);
    DWORD written = 0;
    open = WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()), &written, nullptr);
  }
  DisconnectNamedPipe(pipe);
  CloseHandle(pipe);
  CoUninitialize();
}

}  // namespace

void REPL::start(std::wstring name) {
  bool expected = false;
  if (!enabled.compare_exchange_strong(expected, true)) {
    if (name != pipeName) logger.warn(L"REPL: already serving vista-" + pipeName + L", not vista-" + name);
    return;
  }
  pipeName = name;
  std::thread([path = L"\\\\.\\pipe\\vista-" + name] {
    bool first = true;
    for (;;) {
      HANDLE pipe = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                                     PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                     PIPE_UNLIMITED_INSTANCES, 1 << 16, 1 << 16, 0, nullptr);
      if (pipe == INVALID_HANDLE_VALUE) {
        logger.error(L"REPL: cannot serve " + path + (first ? L" - is another process serving it?" : L""));
        return;
      }
      if (first) logger.info(L"REPL: serving " + path);
      first = false;
      if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
        CloseHandle(pipe);
        continue;
      }
      std::thread(serve, pipe).detach();
    }
  }).detach();
}
