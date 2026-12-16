// Use the existing desktop's Shell object. Launching a browser in Blockland's process
// tree can keep Steam tracking the game for as long as the browser runs in the background.
#include "browser.hpp"

#include <windows.h>
#include <exdisp.h>
#include <shlobj.h>
#include <shldisp.h>
#include <winhttp.h>
#include <wrl/client.h>

namespace {

using Microsoft::WRL::ComPtr;

bool isWebLink(const std::wstring &url) {
  if (_wcsnicmp(url.c_str(), L"http://", 7) && _wcsnicmp(url.c_str(), L"https://", 8))
    return false;
  for (wchar_t ch : url)
    if (ch <= L' ' || ch == 0x7f || ch == L'"' || ch == L'\\' || ch == L'<' || ch == L'>')
      return false;

  URL_COMPONENTS parts = {};
  parts.dwStructSize = sizeof(parts);
  parts.dwHostNameLength = (DWORD)-1;
  return WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &parts) && parts.dwHostNameLength != 0;
}

bool openFromDesktop(const std::wstring &url) {
  ComPtr<IShellWindows> windows;
  if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&windows))))
    return false;

  VARIANT location = {}, empty = {};
  location.vt = VT_I4;
  location.lVal = CSIDL_DESKTOP;
  long hwnd = 0;
  ComPtr<IDispatch> desktop;
  if (windows->FindWindowSW(&location, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &desktop) != S_OK)
    return false;

  ComPtr<IServiceProvider> services;
  ComPtr<IShellBrowser> browser;
  ComPtr<IShellView> view;
  ComPtr<IDispatch> background;
  ComPtr<IShellFolderViewDual> folder;
  ComPtr<IDispatch> app;
  ComPtr<IShellDispatch2> shell;
  if (FAILED(desktop.As(&services)) ||
      FAILED(services->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
      FAILED(browser->QueryActiveShellView(&view)) ||
      FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&background))) ||
      FAILED(background.As(&folder)) ||
      FAILED(folder->get_Application(&app)) || FAILED(app.As(&shell)))
    return false;

  // Pass the entire URL as a single BSTR. There is no command line or script to quote.
  BSTR target = SysAllocString(url.c_str());
  if (!target)
    return false;
  HRESULT result = shell->ShellExecute(target, empty, empty, empty, empty);
  SysFreeString(target);
  return result == S_OK;
}

} // namespace

bool openBrowserLink(const std::wstring &url) {
  if (!isWebLink(url))
    return false;

  HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  if (FAILED(init) && init != RPC_E_CHANGED_MODE)
    return false;
  bool opened = openFromDesktop(url);
  if (SUCCEEDED(init))
    CoUninitialize();
  return opened;
}
