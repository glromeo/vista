#include "webview.h"
#include "logger.h"
#include <filesystem>
#include <functional>
#include <shlwapi.h>
#include <string>
#include <wrl.h>
#include <rapidjson/document.h>
#include "interop_js.h"

using namespace Microsoft::WRL;

std::wstring normalizePath(std::wstring path) {
  std::replace(path.begin(), path.end(), L'\\', L'/');
  return path;
}

static std::wstring toJson(const bool value) {
  return value ? L"true" : L"false";
}

static std::wstring toJson(const std::wstring& value) {
  std::wstring result;
  for (wchar_t ch : value) {
    switch (ch) {
      case L'\\': result += L"\\\\"; break;
      case L'"':  result += L"\\\""; break;
      case L'\n': result += L"\\n"; break;
      case L'\r': result += L"\\r"; break;
      case L'\t': result += L"\\t"; break;
      default:    result += ch; break;
    }
  }
  return L'\"' + result + L'\"';
}

static std::wstring toJson(const Options& opts) {
  std::wstring json = L"{\n";
  json += L"  \"webRoot\": " + toJson(normalizePath(opts.webRoot)) + L"\n";
  json += L"}";
  return json;
}

void WebView::setupWebInterop(wil::com_ptr<ICoreWebView2_3> ext) const {

  std::wstring iife = L"(" + std::wstring(Vista::INTEROP_SCRIPT) + L")(" + toJson(opts) + L");";
  view->AddScriptToExecuteOnDocumentCreated(iife.c_str(), nullptr);

  EventRegistrationToken token;
  view->add_WebMessageReceived(
    Callback<ICoreWebView2WebMessageReceivedEventHandler>(
      [this](ICoreWebView2* webview, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
        wil::unique_cotaskmem_string input;
        if (args->get_WebMessageAsJson(&input) == S_OK) {
          onJsonWebMessage(input.get());
        } else if (args->TryGetWebMessageAsString(&input) == S_OK) {
          onTextWebMessage(input.get());
        } else {
          webview->PostWebMessageAsJson(L"{\"type\":\"error\",\"message\":\"type error\"}");
        }
        return S_OK;
      }
    ).Get(),
    &token
  );
}

void SimulateWinZKeyPress() {
  INPUT inputs[4] = {};
  // Press Win key
  inputs[0].type = INPUT_KEYBOARD;
  inputs[0].ki.wVk = VK_LWIN;
  // Press Z key
  inputs[1].type = INPUT_KEYBOARD;
  inputs[1].ki.wVk = 'Z';
  // Release Z key
  inputs[2].type = INPUT_KEYBOARD;
  inputs[2].ki.wVk = 'Z';
  inputs[2].ki.dwFlags = KEYEVENTF_KEYUP;
  // Release Win key
  inputs[3].type = INPUT_KEYBOARD;
  inputs[3].ki.wVk = VK_LWIN;
  inputs[3].ki.dwFlags = KEYEVENTF_KEYUP;
  SendInput(4, inputs, sizeof(INPUT));
}

void WebView::onJsonWebMessage(const wchar_t* txt) const {
  int utf8len = WideCharToMultiByte(CP_UTF8, 0, txt, -1, nullptr, 0, nullptr, nullptr);
  std::string json(utf8len - 1, 0);
  WideCharToMultiByte(CP_UTF8, 0, txt, -1, &json[0], utf8len, nullptr, nullptr);

  rapidjson::Document doc;
  doc.Parse(json.c_str());

  if (doc.HasMember("type")) {
    const std::string_view type = doc["type"].GetString();
    if (type == "dragstart") {
      if (!dragInfo && doc.HasMember("payload")) {
        const auto& payload = doc["payload"];
        if (payload.HasMember("startX") && payload.HasMember("startY")) {
          dragStart(payload["startX"].GetInt(), payload["startY"].GetInt());
        }
      }
    } else if (type == "drag") {
      if (dragInfo && doc.HasMember("payload")) {
        const auto& payload = doc["payload"];
        if (payload.HasMember("x") && payload.HasMember("y")) {
          dragMove(payload["x"].GetInt(), payload["y"].GetInt());
        }
      }
    } else if (type == "dragend") {
      if (dragInfo) {
        dragInfo.reset();
      }
    } else if (type == "minimize") {
      ShowWindow(hWnd, SW_MINIMIZE);
    } else if (type == "maximize") {
      ShowWindow(hWnd, SW_MAXIMIZE);
    } else if (type == "restore") {
      ShowWindow(hWnd, SW_RESTORE);
    } else if (type == "snap") {
      SimulateWinZKeyPress();
    } else if (type == "close") {
      PostMessageW(hWnd, WM_CLOSE, 0, 0);
    }
  }
}

void WebView::onTextWebMessage(const wchar_t* txt) const {
  if (txt) {
    logger.debug(std::wstring(L"WebMessage received: ") + txt);
  }
}