#include "webview.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <shlwapi.h>
#include <string>
#include <wrl.h>

using namespace Microsoft::WRL;

void WebView::setupWebResources(wil::com_ptr<ICoreWebView2_3> ext) const {
  ext->SetVirtualHostNameToFolderMapping(
    L"web.local",
    opts.webRoot.c_str(),
    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW
  );
}

constexpr int VIRTUAL_PREFIX_LENGTH = 8; // Length of "vista://"

std::wstring GetRelativePath(const wil::com_ptr<ICoreWebView2WebResourceRequest>& request) {
  wil::unique_cotaskmem_string uri;
  request->get_Uri(&uri);

  std::wstring url(uri.get());

  std::wstring virtualPath = url.substr(VIRTUAL_PREFIX_LENGTH);
  if (virtualPath.empty() || virtualPath == L"/") {
    virtualPath = L"/index.html";
  }

  size_t queryPos = virtualPath.find(L'?');
  if (queryPos != std::wstring::npos) {
    virtualPath = virtualPath.substr(0, queryPos);
  }
  size_t fragmentPos = virtualPath.find(L'#');
  if (fragmentPos != std::wstring::npos) {
    virtualPath = virtualPath.substr(0, fragmentPos);
  }

  if (!virtualPath.empty() && virtualPath[0] == L'/') {
    return virtualPath.substr(1);
  }
  return virtualPath;
}

std::string LoadFile(const std::wstring& filePath) {
  std::ifstream file(filePath, std::ios::binary | std::ios::ate);
  if (!file.is_open()) return "";

  std::streamsize size = file.tellg();
  file.seekg(0, std::ios::beg);

  std::string content(size, '\0');
  if (!file.read(content.data(), size)) return "";

  return content;
}

std::string GetMimeType(const std::wstring& ext) {
  if (ext == L".html" || ext == L".htm") return "text/html";
  if (ext == L".css") return "text/css";
  if (ext == L".js") return "application/javascript";
  if (ext == L".json") return "application/json";
  if (ext == L".png") return "image/png";
  if (ext == L".jpg" || ext == L".jpeg") return "image/jpeg";
  if (ext == L".svg") return "image/svg+xml";
  if (ext == L".woff") return "font/woff";
  if (ext == L".woff2") return "font/woff2";
  if (ext == L".ttf") return "font/ttf";
  if (ext == L".ico") return "image/x-icon";
  return "application/octet-stream";
}

/**
 * NOTE: This is not wired at the moment, only virtual host 'web.local' works
 */
void WebView::setupResourceHandler() const {

  wil::com_ptr<ICoreWebView2_22> view_22 = view.try_query<ICoreWebView2_22>();
  if (!view_22) {
    throw std::runtime_error("ICoreWebView2_22 interface version not available");
  }

  if (FAILED(view_22->AddWebResourceRequestedFilterWithRequestSourceKinds(
    L"vista://*",
    COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
    COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL
  ))) {
    throw std::runtime_error("Failed to add web resource filter");
  }

  // Token identifies this event handler registration.
  // Could be used later with remove_WebResourceRequested(token) to unregister
  // not needed here since the handler remains active for the WebView's entire lifetime.
  EventRegistrationToken token;

  if (FAILED(view->add_WebResourceRequested(
    Callback<ICoreWebView2WebResourceRequestedEventHandler>(
      [this](ICoreWebView2* sender, ICoreWebView2WebResourceRequestedEventArgs* args) {
        wil::com_ptr<ICoreWebView2WebResourceRequest> request;
        args->get_Request(&request);

        std::wstring relPath = GetRelativePath(request);

        // Build full file path: webRoot/relPath
        std::filesystem::path filePath = std::filesystem::path(opts.webRoot) / relPath;

        // Security: ensure the resolved path is within webRoot
        std::filesystem::path canonicalWebRoot = std::filesystem::absolute(opts.webRoot);
        std::filesystem::path canonicalFilePath = std::filesystem::absolute(filePath);

        if (canonicalFilePath.wstring().find(canonicalWebRoot.wstring()) != 0) {
          // Path traversal attempt - reject
          return S_OK;
        }

        // Check if file exists
        if (!std::filesystem::exists(filePath)) {
          // 404 - File not found
          return S_OK;
        }

        // Load file from disk
        std::string content = LoadFile(filePath.wstring());
        if (content.empty()) return S_OK;

        // Create memory stream
        IStream* stream = SHCreateMemStream(
          reinterpret_cast<const BYTE*>(content.data()),
          static_cast<UINT>(content.size())
        );

        if (!stream) return E_FAIL;

        // Create response
        std::string mimeType = GetMimeType(filePath.extension().wstring());
        std::wstring headers = L"Content-Type: " + std::wstring(mimeType.begin(), mimeType.end());

        wil::com_ptr<ICoreWebView2WebResourceResponse> response;
        env->CreateWebResourceResponse(
          stream,
          200,
          L"OK",
          headers.c_str(),
          &response
        );

        args->put_Response(response.get());
        stream->Release();

        return S_OK;
      }).Get(),
    &token
  ))) {
    throw std::runtime_error("Failed to register WebResourceRequested event handler");
  }
}
