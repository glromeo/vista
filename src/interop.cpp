#include "webview.h"
#include "logger.h"
#include <filesystem>
#include <functional>
#include <shlwapi.h>
#include <string>
#include <wrl.h>
#include <algorithm>
#include <cmath>
#include <dispex.h>
#include <optional>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include "interop_js.h"

using namespace Microsoft::WRL;

class MetricsHostObject : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IDispatch> {
  wil::com_ptr<ICoreWebView2Environment> env;
  wil::com_ptr<ICoreWebView2_20> view;
  static constexpr DISPID DISPID_PROCESS_INFOS = 1;

public:
  MetricsHostObject(wil::com_ptr<ICoreWebView2Environment> e, wil::com_ptr<ICoreWebView2_20> v)
    : env(std::move(e)), view(std::move(v)) {}

  HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT *pctinfo) override {
    *pctinfo = 0;
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo **ppTInfo) override {
    *ppTInfo = nullptr;
    return E_NOTIMPL;
  }

  HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR *names, UINT count, LCID, DISPID *dispIds) override {
    for (UINT i = 0; i < count; i++) {
      if (_wcsicmp(names[i], L"getProcessInfos") == 0) { dispIds[i] = DISPID_PROCESS_INFOS; } else {
        dispIds[i] = DISPID_UNKNOWN;
        return DISP_E_UNKNOWNNAME;
      }
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE Invoke(DISPID dispId, REFIID, LCID, WORD flags, DISPPARAMS *params, VARIANT *result,
                                   EXCEPINFO *,
                                   UINT *) override {
    if (dispId == DISPID_PROCESS_INFOS && (flags & DISPATCH_METHOD)) {
      // Extract callback parameter
      if (!params || params->cArgs != 1 || params->rgvarg[0].vt != VT_DISPATCH) { return DISP_E_BADPARAMCOUNT; }

      IDispatch *callback = params->rgvarg[0].pdispVal;
      if (!callback) { return E_INVALIDARG; }

      // AddRef to keep callback alive
      callback->AddRef();

      auto env14 = env.try_query<ICoreWebView2Environment14>();
      if (!env14) {
        logger.error(L"ICoreWebView2Environment14 not available");

        // Invoke callback with empty result
        VARIANT arg;
        arg.vt = VT_BSTR;
        arg.bstrVal = SysAllocString(L"{}");
        DISPPARAMS dispParams = {&arg, nullptr, 1, 0};
        callback->Invoke(DISPID_VALUE, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dispParams, nullptr, nullptr,
                         nullptr);
        SysFreeString(arg.bstrVal);
        callback->Release();

        return S_OK;
      }

      struct ProcessInfos {
        INT32 browser = 0,
              gpu = 0,
              renderer = 0;
        std::vector<INT32> utilities;
      };

      env14->GetProcessExtendedInfos(Callback<ICoreWebView2GetProcessExtendedInfosCompletedHandler>(
          [this, callback](HRESULT hr, ICoreWebView2ProcessExtendedInfoCollection *collection) -> HRESULT {
            ProcessInfos infos;

            if (collection) {
              UINT32 count = 0;
              collection->get_Count(&count);

              // Get this WebView's main frame ID
              UINT32 mainFrameId = 0;
              view->get_FrameId(&mainFrameId);

              wil::com_ptr<ICoreWebView2ProcessExtendedInfo> extInfo;
              wil::com_ptr<ICoreWebView2ProcessInfo> info;
              INT32 pid = 0;
              COREWEBVIEW2_PROCESS_KIND kind;

              for (UINT32 i = 0; i < count; i++) {
                collection->GetValueAtIndex(i, &extInfo);
                extInfo->get_ProcessInfo(&info);
                info->get_ProcessId(&pid);
                info->get_Kind(&kind);

                switch (kind) {
                  case COREWEBVIEW2_PROCESS_KIND_BROWSER: infos.browser = pid;
                    break;
                  case COREWEBVIEW2_PROCESS_KIND_GPU: infos.gpu = pid;
                    break;
                  case COREWEBVIEW2_PROCESS_KIND_UTILITY: infos.utilities.push_back(pid);
                    break;
                  case COREWEBVIEW2_PROCESS_KIND_RENDERER: {
                    wil::com_ptr<ICoreWebView2FrameInfoCollection> frames;
                    if (FAILED(extInfo->get_AssociatedFrameInfos(&frames)) || !frames)
                      break;

                    wil::com_ptr<ICoreWebView2FrameInfoCollectionIterator> it;
                    if (FAILED(frames->GetIterator(&it)) || !it)
                      break;

                    BOOL hasCurrent = FALSE;
                    while (SUCCEEDED(it->get_HasCurrent(&hasCurrent)) && hasCurrent) {
                      wil::com_ptr<ICoreWebView2FrameInfo> frameInfo;
                      if (SUCCEEDED(it->GetCurrent(&frameInfo)) && frameInfo) {
                        if (auto frameInfo2 = frameInfo.try_query<ICoreWebView2FrameInfo2>()) {
                          UINT32 frameId = 0;
                          if (SUCCEEDED(frameInfo2->get_FrameId(&frameId)) && frameId == mainFrameId) {
                            infos.renderer = pid;
                            break;
                          }
                        }
                      }
                      it->MoveNext(&hasCurrent);
                    }
                    break;
                  }
                  default: break;
                }
              }
            }

            // Build JSON result
            auto toArray = [](const std::vector<INT32> &v) {
              std::wstring s = L"[";
              for (size_t i = 0; i < v.size(); i++) {
                if (i > 0)
                  s += L",";
                s += std::to_wstring(v[i]);
              }
              return s + L"]";
            };

            std::wstring json = L"{\"pids\":{";
            json += L"\"browser\":" + std::to_wstring(infos.browser);
            json += L",\"renderer\":" + std::to_wstring(infos.renderer);
            json += L",\"gpu\":" + std::to_wstring(infos.gpu);
            json += L",\"utility\":" + toArray(infos.utilities);
            json += L"}}";

            // Invoke JavaScript callback with result
            VARIANT arg;
            arg.vt = VT_BSTR;
            arg.bstrVal = SysAllocString(json.c_str());
            DISPPARAMS dispParams = {&arg, nullptr, 1, 0};
            callback->Invoke(DISPID_VALUE, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dispParams, nullptr,
                             nullptr, nullptr);
            SysFreeString(arg.bstrVal);
            callback->Release();

            return S_OK;
          }).Get());

      // Return immediately - callback will be invoked asynchronously
      return S_OK;
    }
    return DISP_E_MEMBERNOTFOUND;
  }
};

std::wstring normalizePath(std::wstring path) {
  std::replace(path.begin(), path.end(), L'\\', L'/');
  return path;
}

static std::wstring toJson(const bool value) { return value ? L"true" : L"false"; }

static std::wstring toJson(const std::wstring &value) {
  std::wstring result;
  for (wchar_t ch : value) {
    switch (ch) {
      case L'\\': result += L"\\\\";
        break;
      case L'"': result += L"\\\"";
        break;
      case L'\n': result += L"\\n";
        break;
      case L'\r': result += L"\\r";
        break;
      case L'\t': result += L"\\t";
        break;
      default: result += ch;
        break;
    }
  }
  return L'\"' + result + L'\"';
}

static std::wstring toJson(const Options &opts) {
  std::wstring json = L"{\n";
  json += L"  \"webRoot\": " + toJson(normalizePath(opts.webRoot)) + L",\n";
  // already JSON: what rapidjson wrote out of an "open" message, or null
  json += L"  \"state\": " + opts.state + L"\n";
  json += L"}";
  return json;
}

void WebView::setupWebInterop(wil::com_ptr<ICoreWebView2_3> ext) const {
  std::wstring iife = L"(" + std::wstring(Vista::INTEROP_SCRIPT) + L")(" + toJson(opts) + L");";
  view->AddScriptToExecuteOnDocumentCreated(iife.c_str(), nullptr);

  auto view20 = view.try_query<ICoreWebView2_20>();
  if (!view20) { logger.error(L"ICoreWebView2_20 not available for frame ID support"); }

  auto metrics = Make<MetricsHostObject>(env, view20);
  VARIANT var;
  var.vt = VT_DISPATCH;
  var.pdispVal = metrics.Get();
  view->AddHostObjectToScript(L"metrics", &var);

  EventRegistrationToken token;
  // a page navigated to - or reloaded - has to ask again to handle closing
  view->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [this](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *) -> HRESULT {
            asksBeforeClose = false;
            return S_OK;
          }).Get(),
      &token);
  // the page has run its scripts - placed its window, if it does: there is something to show. A
  // page in a hidden window never gets to its load event, so NavigationCompleted is only for one
  // that failed to load
  if (auto view2 = view.try_query<ICoreWebView2_2>()) {
    view2->add_DOMContentLoaded(
        Callback<ICoreWebView2DOMContentLoadedEventHandler>(
            [this](ICoreWebView2 *, ICoreWebView2DOMContentLoadedEventArgs *) -> HRESULT {
              show();
              return S_OK;
            }).Get(),
        &token);
  }
  view->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [this](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *) -> HRESULT {
            show();
            return S_OK;
          }).Get(),
      &token);
  view->add_WebMessageReceived(
      Callback<ICoreWebView2WebMessageReceivedEventHandler>(
          [this](ICoreWebView2 *webview, ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT {
            wil::unique_cotaskmem_string input;
            if (args->get_WebMessageAsJson(&input) == S_OK) { onJsonWebMessage(input.get()); } else if (
              args->TryGetWebMessageAsString(&input) == S_OK) { onTextWebMessage(input.get()); } else {
              webview->PostWebMessageAsJson(L"{\"type\":\"error\",\"message\":\"type error\"}");
            }
            return S_OK;
          }
          ).Get(),
      &token
      );
}

// A member as a whole number, if it is a number at all: a pointer event's coordinates are
// fractional at scaling above 100%
static std::optional<int> numberOf(const rapidjson::Value &object, const char *name) {
  if (!object.IsObject() || !object.HasMember(name) || !object[name].IsNumber()) return std::nullopt;
  return static_cast<int>(std::lround(object[name].GetDouble()));
}

// {x, y, width, height, maximized} as the page sends it back, or nothing if any of it is missing
static std::optional<Placement> placementOf(const rapidjson::Value &object) {
  auto x = numberOf(object, "x"), y = numberOf(object, "y");
  auto width = numberOf(object, "width"), height = numberOf(object, "height");
  if (!x || !y || !width || !height) return std::nullopt;
  const bool maximized = object.HasMember("maximized") && object["maximized"].IsBool() && object["maximized"].GetBool();
  return Placement{*x, *y, *width, *height, maximized};
}

static std::wstring toWide(const char *utf8) {
  const int length = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
  std::wstring wide(length > 0 ? length - 1 : 0, 0);
  if (length > 1) MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide.data(), length);
  return wide;
}

void WebView::onJsonWebMessage(const wchar_t *txt) const {
  int utf8len = WideCharToMultiByte(CP_UTF8, 0, txt, -1, nullptr, 0, nullptr, nullptr);
  std::string json(utf8len - 1, 0);
  WideCharToMultiByte(CP_UTF8, 0, txt, -1, &json[0], utf8len, nullptr, nullptr);

  rapidjson::Document doc;
  doc.Parse(json.c_str());

  // rapidjson asserts - aborting the process - on a getter of the wrong type, so check before every get
  if (doc.IsObject() && doc.HasMember("type") && doc["type"].IsString()) {
    const std::string_view type = doc["type"].GetString();
    static const rapidjson::Value none;
    const auto &payload = doc.HasMember("payload") && doc["payload"].IsObject() ? doc["payload"] : none;
    const auto number = [&payload](const char *name) { return numberOf(payload, name); };
    if (type == "dragstart") {
      auto x = number("startX"), y = number("startY");
      if (!dragInfo && x && y) dragStart(*x, *y);
    } else if (type == "drag") {
      auto x = number("x"), y = number("y");
      if (dragInfo && x && y) dragMove(*x, *y);
    } else if (type == "dragend") {
      if (dragInfo) {
        dragInfo.reset();
        // reported here: moving the window with SetWindowPos ends no size-move loop
        postPlacement();
      }
    } else if (type == "minimize") {
      ShowWindow(hWnd, SW_MINIMIZE);
    } else if (type == "maximize") {
      ShowWindow(hWnd, SW_MAXIMIZE);
    } else if (type == "restore") {
      ShowWindow(hWnd, SW_RESTORE);
    } else if (type == "snap") {
      snap();
    } else if (type == "unsnap") {
      unsnap(number("x").value_or(0), number("y").value_or(0), number("width").value_or(0), number("height").value_or(0));
    } else if (type == "close") {
      // the page's own close: not asked again
      forceClose = true;
      PostMessageW(hWnd, WM_CLOSE, 0, 0);
    } else if (type == "requestClose") {
      // as the window's own close button would: the page's onClose handler is asked
      PostMessageW(hWnd, WM_CLOSE, 0, 0);
    } else if (type == "handlesClose") {
      asksBeforeClose = true;
    } else if (type == "quit") {
      quitAll();
    } else if (type == "placement") {
      postPlacement();
    } else if (type == "setPlacement") {
      // reported back: SetWindowPlacement ends no size-move loop, and the page may hold a stale one
      if (auto placement = placementOf(payload); placement && applyPlacement(*placement)) postPlacement();
    } else if (type == "open") {
      const int width = number("width").value_or(0), height = number("height").value_or(0);
      std::wstring state = L"null", url;
      std::optional<Placement> placement;
      if (payload.IsObject()) {
        if (payload.HasMember("placement")) placement = placementOf(payload["placement"]);
        if (payload.HasMember("url") && payload["url"].IsString()) url = toWide(payload["url"].GetString());
        if (payload.HasMember("state")) {
          rapidjson::StringBuffer buffer;
          rapidjson::Writer writer(buffer);
          payload["state"].Accept(writer);
          state = toWide(buffer.GetString());
        }
      }
      open(width, height, std::move(state), std::move(url), placement);
    } else if (type == "takeDragImage") {
      const auto real = [&payload](const char *name) {
        return payload.HasMember(name) && payload[name].IsNumber() ? payload[name].GetDouble() : 0.0;
      };
      std::vector<DragShape> shapes;
      if (payload.HasMember("shapes") && payload["shapes"].IsArray()) {
        for (const auto &shape : payload["shapes"].GetArray()) {
          if (!shape.IsObject()) continue;
          const auto of = [&shape](const char *name) {
            return shape.HasMember(name) && shape[name].IsNumber() ? shape[name].GetDouble() : 0.0;
          };
          shapes.push_back({of("x"), of("y"), of("width"), of("height"), of("radius")});
        }
      }
      takeDragImage(number("x").value_or(0), number("y").value_or(0), number("width").value_or(0), number("height").value_or(0),
                    payload.HasMember("scale") && payload["scale"].IsNumber() ? payload["scale"].GetDouble() : 1.0,
                    real("atX"), real("atY"), shapes);
      // taken: the page may move what it showed there
      view->PostWebMessageAsJson(L"{\"type\":\"dragImageTaken\"}");
    } else if (type == "showDragImage") {
      showDragImage();
    } else if (type == "hideDragImage") {
      hideDragImage();
    }
  }
}

void WebView::onTextWebMessage(const wchar_t *txt) const {
  if (txt) { logger.debug(std::wstring(L"WebMessage received: ") + txt); }
}