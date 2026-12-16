// BlHttps: HTTPS (and plain HTTP) requests for Blockland's TorqueScript.
//
// Blockland's TCPObject and HTTPObject only speak plain TCP, so they cannot reach a site that
// requires TLS. This module hands each request to Windows' own HTTP stack (WinHTTP, with TLS by
// Schannel) on a background thread and calls a TorqueScript function back on the main thread
// once the answer is in. RedBlocklandLoader loads it from modules/ in both the client and a
// dedicated server.
//
//   httpsRequest(method, url, body, headers, callback, object)  -> request id, 0 on a bad URL
//   httpsGet(url, callback, object)
//   httpsPost(url, body, contentType, callback, object)
//     callback(%id, %status, %body, %error), or %object.callback(%id, %status, %body, %error)
//     %status is the HTTP status code, or 0 when the request failed (%error says why).
//   httpsGetHeader(id, name)   a response header, inside the callback only
//   httpsCancel(id)            drop the callback of a request still in flight
//   httpsPending()             requests whose callback has not run yet
//   httpsUrlEncode(string)     percent-encode for a query string or form body
//   httpsJsonQuote(string)     a JSON string literal, quotes included
//   httpsOpenInBrowser(url)    open a web link through the Windows desktop
//   getUnixTime()              seconds since 1970-01-01 UTC
//
// Text is converted between Blockland's Windows-1252 strings and UTF-8 on the wire: request
// bodies, headers and URLs go out as UTF-8, and a UTF-8 response comes back as Windows-1252.

#include <windows.h>
#include <winhttp.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <string>

#include "browser.hpp"
#include "redoblhooks/RedoBlHooks.hpp"
#include "tge/TSFuncs.hpp"

#ifndef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
#define WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3 0x00002000
#endif
#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#define WINHTTP_DECOMPRESSION_FLAG_ALL 3
#endif

namespace {

const int kWorkers = 4;
const size_t kMaxResponse = 32 * 1024 * 1024;
const int kDispatchMs = 32;
const int kMaxCallbacksPerTick = 64;

// ---------------------------------------------------------------------------------------------
// Text conversion

std::wstring toWide(const std::string &s, UINT codePage) {
  if (s.empty())
    return L"";
  int n = MultiByteToWideChar(codePage, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring out(n, L'\0');
  MultiByteToWideChar(codePage, 0, s.data(), (int)s.size(), &out[0], n);
  return out;
}

std::string fromWide(const std::wstring &w, UINT codePage) {
  if (w.empty())
    return "";
  int n = WideCharToMultiByte(codePage, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string out(n, '\0');
  WideCharToMultiByte(codePage, 0, w.data(), (int)w.size(), &out[0], n, nullptr, nullptr);
  return out;
}

std::string blToUtf8(const std::string &s) { return fromWide(toWide(s, 1252), CP_UTF8); }

// A response is converted only when it is valid UTF-8; anything else is passed on as it came.
std::string utf8ToBl(const std::string &s) {
  if (s.empty())
    return s;
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0)
    return s;
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &w[0], n);
  return fromWide(w, 1252);
}

std::string winhttpError(DWORD err) {
  wchar_t *msg = nullptr;
  DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE |
                                 FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             GetModuleHandleW(L"winhttp.dll"), err, 0, (LPWSTR)&msg, 0, nullptr);
  std::string text;
  if (len && msg) {
    text = fromWide(std::wstring(msg, len), 1252);
    LocalFree(msg);
  }
  while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ' || text.back() == '.'))
    text.pop_back();
  char code[16];
  snprintf(code, sizeof(code), "%lu", (unsigned long)err);
  return text.empty() ? std::string("WinHTTP error ") + code : std::string(code) + " " + text;
}

// ---------------------------------------------------------------------------------------------
// Requests

struct Job {
  int id = 0;
  std::wstring method;
  std::wstring host;
  INTERNET_PORT port = 0;
  std::wstring path;
  bool secure = false;
  std::wstring headers;
  std::string body;
  std::string callback;
  std::string object;
  bool canceled = false;

  int status = 0;
  std::string error;
  std::string responseHeaders;
  std::string responseBody;
};

// Leaked on purpose: worker threads may still hold them while the process exits.
std::mutex &mu = *new std::mutex;
std::condition_variable &wake = *new std::condition_variable;
std::deque<Job *> &queued = *new std::deque<Job *>;
std::deque<Job *> &finished = *new std::deque<Job *>;
std::map<int, Job *> &live = *new std::map<int, Job *>;

HINTERNET session = nullptr;
int nextId = 1;
bool workersStarted = false;
Job *current = nullptr; // the job whose callback is running

bool openSession() {
  if (session)
    return true;
  session = WinHttpOpen(L"Blockland-BlHttps/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                        WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session) // before Windows 8.1, or under Wine
    session = WinHttpOpen(L"Blockland-BlHttps/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                          WINHTTP_NO_PROXY_BYPASS, 0);
  if (!session)
    return false;

  DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
  if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
    protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
    WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
  }
  DWORD decompress = WINHTTP_DECOMPRESSION_FLAG_ALL;
  WinHttpSetOption(session, WINHTTP_OPTION_DECOMPRESSION, &decompress, sizeof(decompress));
  WinHttpSetTimeouts(session, 10000, 10000, 30000, 30000);
  return true;
}

void perform(Job *job) {
  HINTERNET connect = WinHttpConnect(session, job->host.c_str(), job->port, 0);
  if (!connect) {
    job->error = winhttpError(GetLastError());
    return;
  }
  HINTERNET request = WinHttpOpenRequest(connect, job->method.c_str(), job->path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                         WINHTTP_DEFAULT_ACCEPT_TYPES, job->secure ? WINHTTP_FLAG_SECURE : 0);
  if (!request) {
    job->error = winhttpError(GetLastError());
    WinHttpCloseHandle(connect);
    return;
  }

  bool ok = true;
  if (!job->headers.empty() &&
      !WinHttpAddRequestHeaders(request, job->headers.c_str(), (DWORD)-1L,
                                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE))
    ok = false;

  DWORD bodyLen = (DWORD)job->body.size();
  if (ok && (!WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 bodyLen ? (LPVOID)job->body.data() : WINHTTP_NO_REQUEST_DATA, bodyLen, bodyLen, 0) ||
             !WinHttpReceiveResponse(request, nullptr)))
    ok = false;

  if (ok) {
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &size, WINHTTP_NO_HEADER_INDEX);

    size = 0;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr, &size,
                        WINHTTP_NO_HEADER_INDEX);
    if (size) {
      std::wstring raw(size / sizeof(wchar_t), L'\0');
      if (WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, &raw[0], &size,
                              WINHTTP_NO_HEADER_INDEX)) {
        raw.resize(size / sizeof(wchar_t));
        job->responseHeaders = fromWide(raw, 1252);
      }
    }

    std::string body;
    for (;;) {
      DWORD available = 0;
      if (!WinHttpQueryDataAvailable(request, &available)) {
        ok = false;
        break;
      }
      if (available == 0)
        break;
      if (body.size() + available > kMaxResponse) {
        job->error = "response larger than 32 MB";
        break;
      }
      size_t at = body.size();
      body.resize(at + available);
      DWORD read = 0;
      if (!WinHttpReadData(request, &body[at], available, &read)) {
        ok = false;
        break;
      }
      body.resize(at + read);
    }
    if (ok && job->error.empty()) {
      job->status = (int)status;
      job->responseBody = utf8ToBl(body);
    }
  }
  if (!ok)
    job->error = winhttpError(GetLastError());

  WinHttpCloseHandle(request);
  WinHttpCloseHandle(connect);
}

DWORD WINAPI worker(LPVOID) {
  for (;;) {
    Job *job;
    {
      std::unique_lock<std::mutex> lock(mu);
      wake.wait(lock, [] { return !queued.empty(); });
      job = queued.front();
      queued.pop_front();
    }
    perform(job);
    std::lock_guard<std::mutex> lock(mu);
    finished.push_back(job);
  }
}

void scheduleDispatch() {
  tsf_Evalf("if (!isEventPending($HTTPS::Dispatch)) $HTTPS::Dispatch = schedule(%d, 0, httpsDispatch);",
            kDispatchMs);
}

bool debugOn() {
  const char *v = tsf_GetVar("$HTTPS::Debug");
  return v && *v && strcmp(v, "0") != 0;
}

// Turns "Name: value" lines separated by \n (or \r\n) into WinHTTP's CRLF block.
std::wstring headerBlock(const char *text) {
  std::string out;
  std::string line;
  for (const char *p = text;; p++) {
    if (*p == '\n' || *p == 0) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
      if (!line.empty()) {
        out += line;
        out += "\r\n";
      }
      line.clear();
      if (*p == 0)
        break;
    } else {
      line += *p;
    }
  }
  return toWide(blToUtf8(out), CP_UTF8);
}

int startRequest(const char *method, const char *url, const char *body, const char *headers, const char *callback,
                 const char *object) {
  if (!openSession()) {
    BlPrintf("BlHttps: cannot open a WinHTTP session (%s)", winhttpError(GetLastError()).c_str());
    return 0;
  }

  std::wstring wurl = toWide(blToUtf8(url), CP_UTF8);
  URL_COMPONENTS parts = {};
  parts.dwStructSize = sizeof(parts);
  parts.dwSchemeLength = (DWORD)-1;
  parts.dwHostNameLength = (DWORD)-1;
  parts.dwUrlPathLength = (DWORD)-1;
  parts.dwExtraInfoLength = (DWORD)-1;
  if (!WinHttpCrackUrl(wurl.c_str(), (DWORD)wurl.size(), 0, &parts) || parts.dwHostNameLength == 0) {
    BlPrintf("BlHttps: bad URL \"%s\"", url);
    return 0;
  }

  Job *job = new Job;
  job->method = toWide(*method ? method : "GET", 1252);
  job->host.assign(parts.lpszHostName, parts.dwHostNameLength);
  job->port = parts.nPort;
  job->secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
  job->path.assign(parts.lpszUrlPath, parts.dwUrlPathLength);
  job->path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
  if (job->path.empty())
    job->path = L"/";
  job->headers = headerBlock(headers);
  job->body = blToUtf8(body);
  job->callback = callback;
  job->object = object;

  {
    std::lock_guard<std::mutex> lock(mu);
    job->id = nextId++;
    live[job->id] = job;
    queued.push_back(job);
    if (!workersStarted) {
      workersStarted = true;
      for (int i = 0; i < kWorkers; i++) {
        HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (t)
          CloseHandle(t);
      }
    }
  }
  wake.notify_one();

  if (debugOn())
    BlPrintf("BlHttps: #%d %s %s", job->id, *method ? method : "GET", url);
  scheduleDispatch();
  return job->id;
}

void runCallback(Job *job) {
  char id[16], status[16];
  snprintf(id, sizeof(id), "%d", job->id);
  snprintf(status, sizeof(status), "%d", job->status);
  const char *cb = job->callback.c_str();
  const char *body = job->responseBody.c_str();
  const char *error = job->error.c_str();

  current = job;
  if (!job->object.empty()) {
    ADDR obj = tsf_FindObject(job->object.c_str());
    if (obj)
      tsf_BlCon__executefSimObj((ADDR *)obj, 5, cb, id, status, body, error);
    else if (debugOn())
      BlPrintf("BlHttps: #%d object %s is gone, no callback", job->id, job->object.c_str());
  } else {
    tsf_BlCon__executef(5, cb, id, status, body, error);
  }
  current = nullptr;
}

// ---------------------------------------------------------------------------------------------
// Console functions

const char *arg(signed int argc, const char *argv[], int i) { return i < argc && argv[i] ? argv[i] : ""; }

signed int ts_httpsRequest(ADDR, signed int argc, const char *argv[]) {
  return startRequest(arg(argc, argv, 1), arg(argc, argv, 2), arg(argc, argv, 3), arg(argc, argv, 4),
                      arg(argc, argv, 5), arg(argc, argv, 6));
}

signed int ts_httpsGet(ADDR, signed int argc, const char *argv[]) {
  return startRequest("GET", arg(argc, argv, 1), "", "", arg(argc, argv, 2), arg(argc, argv, 3));
}

signed int ts_httpsPost(ADDR, signed int argc, const char *argv[]) {
  std::string type = arg(argc, argv, 3);
  if (type.empty())
    type = "application/x-www-form-urlencoded";
  std::string headers = "Content-Type: " + type;
  return startRequest("POST", arg(argc, argv, 1), arg(argc, argv, 2), headers.c_str(), arg(argc, argv, 4),
                      arg(argc, argv, 5));
}

void ts_httpsDispatch(ADDR, signed int, const char *[]) {
  for (int n = 0; n < kMaxCallbacksPerTick; n++) {
    Job *job = nullptr;
    bool canceled = false;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (finished.empty())
        break;
      job = finished.front();
      finished.pop_front();
      live.erase(job->id);
      canceled = job->canceled;
    }
    if (debugOn())
      BlPrintf("BlHttps: #%d done: %d %s(%u bytes)%s", job->id, job->status,
               job->error.empty() ? "" : (job->error + " ").c_str(), (unsigned)job->responseBody.size(),
               canceled ? ", canceled" : "");
    if (!canceled && !job->callback.empty())
      runCallback(job);
    delete job;
  }

  bool more;
  {
    std::lock_guard<std::mutex> lock(mu);
    more = !live.empty();
  }
  if (more)
    scheduleDispatch();
}

signed int ts_httpsPending(ADDR, signed int, const char *[]) {
  std::lock_guard<std::mutex> lock(mu);
  return (signed int)live.size();
}

bool ts_httpsCancel(ADDR, signed int argc, const char *argv[]) {
  int id = atoi(arg(argc, argv, 1));
  std::lock_guard<std::mutex> lock(mu);
  auto it = live.find(id);
  if (it == live.end())
    return false;
  it->second->canceled = true;
  return true;
}

const char *ts_httpsGetHeader(ADDR, signed int argc, const char *argv[]) {
  static std::string value;
  value.clear();
  if (!current || atoi(arg(argc, argv, 1)) != current->id)
    return "";
  std::string name = arg(argc, argv, 2);
  const std::string &raw = current->responseHeaders;
  size_t at = 0;
  while (at < raw.size()) {
    size_t end = raw.find("\r\n", at);
    if (end == std::string::npos)
      end = raw.size();
    size_t colon = raw.find(':', at);
    if (colon != std::string::npos && colon < end && colon - at == name.size() &&
        _strnicmp(raw.c_str() + at, name.c_str(), name.size()) == 0) {
      size_t v = colon + 1;
      while (v < end && raw[v] == ' ')
        v++;
      value = raw.substr(v, end - v);
      break;
    }
    at = end + 2;
  }
  return value.c_str();
}

const char *ts_httpsUrlEncode(ADDR, signed int argc, const char *argv[]) {
  static std::string out;
  static const char *hex = "0123456789ABCDEF";
  std::string in = blToUtf8(arg(argc, argv, 1));
  out.clear();
  for (unsigned char c : in) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ||
        c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out.c_str();
}

const char *ts_httpsJsonQuote(ADDR, signed int argc, const char *argv[]) {
  static std::string out;
  const char *in = arg(argc, argv, 1);
  out = "\"";
  for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
    switch (*p) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (*p < 0x20) {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", *p);
        out += esc;
      } else {
        out += (char)*p;
      }
    }
  }
  out += '"';
  return out.c_str();
}

bool ts_httpsOpenInBrowser(ADDR, signed int argc, const char *argv[]) {
  return openBrowserLink(toWide(arg(argc, argv, 1), 1252));
}

const char *ts_getUnixTime(ADDR, signed int, const char *[]) {
  static char buf[24];
  snprintf(buf, sizeof(buf), "%lld", (long long)time(nullptr));
  return buf;
}

DWORD WINAPI init(LPVOID) {
  if (!rbh_InitInternal())
    return 0;
  if (!tsf_InitInternal())
    return 0;

  tsf_AddConsoleFunc(nullptr, nullptr, "httpsRequest", ts_httpsRequest,
                     "(method, url, body, headers, callback, object) - start an HTTP(S) request; returns its id, "
                     "or 0 on a bad URL. headers: \"Name: value\" lines. Calls callback(id, status, body, error), or "
                     "object.callback(...)",
                     3, 7);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsGet", ts_httpsGet, "(url, callback, object) - GET a URL", 2, 4);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsPost", ts_httpsPost,
                     "(url, body, contentType, callback, object) - POST a body", 3, 6);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsDispatch", ts_httpsDispatch,
                     "() - run the callbacks of finished requests (scheduled by itself)", 1, 1);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsPending", ts_httpsPending,
                     "() - number of requests whose callback has not run yet", 1, 1);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsCancel", ts_httpsCancel,
                     "(id) - drop the callback of a request still in flight", 2, 2);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsGetHeader", ts_httpsGetHeader,
                     "(id, name) - a response header, inside the request's callback", 3, 3);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsUrlEncode", ts_httpsUrlEncode,
                     "(string) - percent-encode (as UTF-8) for a URL or form body", 2, 2);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsJsonQuote", ts_httpsJsonQuote,
                     "(string) - the string as a JSON string literal, quotes included", 2, 2);
  tsf_AddConsoleFunc(nullptr, nullptr, "httpsOpenInBrowser", ts_httpsOpenInBrowser,
                     "(url) - ask the Windows desktop to open an HTTP(S) link in the default browser", 2, 2);
  tsf_AddConsoleFunc(nullptr, nullptr, "getUnixTime", ts_getUnixTime,
                     "() - seconds since 1970-01-01 UTC", 1, 1);

  BlPrintf("BlHttps: loaded, httpsRequest() and friends use WinHTTP (TLS by Windows)");
  return 1;
}

} // namespace

BOOL APIENTRY DllMain(HMODULE instance, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(instance);
    HANDLE t = CreateThread(nullptr, 0, init, nullptr, 0, nullptr);
    if (t)
      CloseHandle(t);
  }
  return TRUE;
}
