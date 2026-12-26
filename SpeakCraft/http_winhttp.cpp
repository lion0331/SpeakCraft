#include "http_winhttp.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {

constexpr size_t kMaxResponseBytes = 16u * 1024u * 1024u; // 16MB 响应体上限

std::wstring Utf8ToWide(const std::string& s) {
 if (s.empty()) return L"";
 if (s.size() > static_cast<size_t>(INT_MAX)) return L"";
 int len = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
 if (len <= 0) return L"";
 std::wstring out(len, L'\0');
 ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), len);
 return out;
}

std::wstring LowerWide(std::wstring s) {
 std::transform(s.begin(), s.end(), s.begin(),
 [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
 return s;
}

struct UrlParts {
 std::wstring host;
 std::wstring path;
 INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
 bool https = true;
};

std::wstring RedactUrlForDisplay(const std::wstring& url) {
 const size_t schemePos = url.find(L"://");
 const size_t hostStart = (schemePos == std::wstring::npos) ? 0 : schemePos + 3;
 const size_t hostEnd = url.find_first_of(L"/?#", hostStart);
 size_t atPos = std::wstring::npos;
 if (hostStart < url.size() && (hostEnd == std::wstring::npos || hostEnd > hostStart)) {
  const size_t lastHostChar = (hostEnd == std::wstring::npos) ? std::wstring::npos : hostEnd - 1;
  atPos = url.rfind(L'@', lastHostChar);
 }
 std::wstring out = url;
 if (atPos != std::wstring::npos && atPos >= hostStart) {
  out = out.substr(0, hostStart) + L"***" + out.substr(atPos);
 }
 // query 可能携带 key/signature 等敏感参数；错误提示/状态栏只保留路径，不展示 query 值。
 size_t queryPos = out.find(L'?', hostStart);
 if (queryPos != std::wstring::npos) {
  out.erase(queryPos);
  out += L"?***";
 }
 size_t hashPos = out.find(L'#', hostStart);
 if (hashPos != std::wstring::npos) {
  out.erase(hashPos);
  out += L"#***";
 }
 return out;
}

bool IsHttpHeaderNameChar(unsigned char c) {
 if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
 switch (c) {
  case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
  case '-': case '.': case '^': case '_': case '`': case '|': case '~':
   return true;
  default:
   return false;
 }
}

bool IsValidHttpHeaderName(const std::string& name) {
 if (name.empty()) return false;
 for (unsigned char c : name) {
  if (!IsHttpHeaderNameChar(c)) return false;
 }
 return true;
}

bool IsValidHttpHeaderValue(const std::string& value) {
 for (unsigned char c : value) {
  if (c == '\r' || c == '\n' || c == 0) return false;
  if ((c < 0x20 && c != '\t') || c == 0x7F) return false;
 }
 return true;
}

bool ParseUrl(const std::wstring& url, UrlParts& parts) {
 size_t schemePos = url.find(L"://");
 size_t hostStart = (schemePos == std::wstring::npos) ? 0 : schemePos + 3;

 std::wstring scheme = (schemePos == std::wstring::npos) ? L"https" : LowerWide(url.substr(0, schemePos));
 if (scheme != L"https" && scheme != L"http") return false;
 parts.https = (scheme == L"https");

 // fragment 不参与 HTTP 请求，先截掉；同时兼容 https://host/path、https://host?x=1。
 std::wstring clean = url;
 const size_t hashPos = clean.find(L'#', hostStart);
 if (hashPos != std::wstring::npos) clean.erase(hashPos);
 const size_t hostEnd = clean.find_first_of(L"/?", hostStart);
 std::wstring hostPort = (hostEnd == std::wstring::npos)
 ? clean.substr(hostStart)
 : clean.substr(hostStart, hostEnd - hostStart);
 if (hostEnd == std::wstring::npos)
  parts.path = L"/";
 else if (clean[hostEnd] == L'?')
  parts.path = L"/" + clean.substr(hostEnd);
 else
  parts.path = clean.substr(hostEnd);

 auto parsePort = [](const std::wstring& text, INTERNET_PORT& port) -> bool {
  if (text.empty()) return false; // 冒号存在但缺少端口（如 host:/path、[::1]:/path）是非法 URL
  unsigned long value = 0;
  for (wchar_t ch : text) {
   if (ch < L'0' || ch > L'9') return false; // 与 eval_api 的严格数字校验保持一致，不接受空白或 '+'
   value = value * 10 + static_cast<unsigned long>(ch - L'0');
   if (value > 65535) return false;
  }
  if (value == 0) return false;
  port = static_cast<INTERNET_PORT>(value);
  return true;
 };

 // 去掉可能存在的 userinfo（user:pass@host），虽然本项目不会用到。
 // 在去掉 userinfo 之前先拒绝控制字符、空白和反斜杠，避免 url 解析器与 WinHTTP 对反斜杠等字符理解不一致。
 for (wchar_t ch : hostPort) {
  if (ch <= 0x20 || ch == 0x7F || ch == L'\\') return false;
 }
 size_t atPos = hostPort.rfind(L'@');
 if (atPos != std::wstring::npos) hostPort = hostPort.substr(atPos + 1);

 parts.port = parts.https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
 auto hasBadHostChar = [](const std::wstring& h) {
  for (wchar_t ch : h) {
   if (ch <= 0x20 || ch == 0x7F || ch == L'\\' || ch == L'@' || ch == L'/' ||
       ch == L'?' || ch == L'#' || ch == L'[' || ch == L']')
    return true;
  }
  return false;
 };
 if (!hostPort.empty() && hostPort.front() == L'[') {
 // IPv6 字面量：[::1]:443
 size_t close = hostPort.find(L']');
 if (close == std::wstring::npos) return false;
 parts.host = LowerWide(hostPort.substr(1, close - 1));
 for (wchar_t ch : parts.host) {
  if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') ||
        ch == L':' || ch == L'.' || ch == L'%'))
   return false;
 }
 if (close + 1 < hostPort.size()) {
  if (hostPort[close + 1] != L':' || !parsePort(hostPort.substr(close + 2), parts.port)) return false;
 }
 } else {
 size_t colon = hostPort.rfind(L':');
 if (colon != std::wstring::npos) {
  parts.host = LowerWide(hostPort.substr(0, colon));
  if (!parsePort(hostPort.substr(colon + 1), parts.port)) return false;
 } else {
 parts.host = LowerWide(hostPort);
 }
 if (parts.host.find(L':') != std::wstring::npos) return false; // 未加方括号的 IPv6 字面量非法
 }
 if (parts.host.empty() || hasBadHostChar(parts.host)) return false;
 // 路径中的控制字符/空白不可能是合法 HTTP 请求目标，提前拒绝避免与 WinHTTP 内部解析产生差异。
 for (wchar_t ch : parts.path) {
  if (ch <= 0x20 || ch == 0x7F) return false;
 }
 return true;
}

bool IsPreSendFailure(DWORD err) {
 // 仅这些错误可以确定性认为请求尚未到达服务端，重试不会造成重复调用/重复计费。
 return err == ERROR_WINHTTP_CANNOT_CONNECT ||
    err == ERROR_WINHTTP_NAME_NOT_RESOLVED ||
    err == ERROR_WINHTTP_SECURE_FAILURE ||
    err == ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED;
}

bool IsDefinite4xxNoBilling(DWORD status) {
 // 只有明确的客户端/鉴权/请求格式拒绝才可确定服务端未进入计费流程；
 // 408/409/425/429 以及未知 4xx 可能是代理/网关或服务端已受理后返回，按保守策略仍视为可能已计费。
 switch (status) {
 case 400: // Bad Request
 case 401: // Unauthorized
 case 403: // Forbidden
 case 404: // Not Found
 case 405: // Method Not Allowed
 case 406: // Not Acceptable
 case 411: // Length Required
 case 413: // Payload Too Large
 case 414: // URI Too Long
 case 415: // Unsupported Media Type
 case 422: // Unprocessable Entity
  return true;
 default:
  return false;
 }
}

bool IsRetryableFailure(DWORD err) {
 // 只重试明显的临时网络失败；证书/客户端证书错误重试不会自行恢复，只会无谓等待。
 return err == ERROR_WINHTTP_CANNOT_CONNECT ||
    err == ERROR_WINHTTP_NAME_NOT_RESOLVED;
}

// 异常/提前返回时统一关闭 WinHTTP 句柄；声明顺序保证 request -> connect -> session 逆序析构。
struct WinHttpHandleGuard {
 HINTERNET* handle = nullptr;

 ~WinHttpHandleGuard() {
  if (handle && *handle) {
   ::WinHttpCloseHandle(*handle);
   *handle = nullptr;
  }
 }
};

} // namespace

HttpResponse HttpPost(const std::wstring& url,
 const std::vector<std::pair<std::string, std::string>>& headers,
 const std::string& body,
 DWORD timeoutMs,
 bool* requestAttempted) {
 HttpResponse result;
 if (requestAttempted) *requestAttempted = false;
 UrlParts parts;
 if (!ParseUrl(url, parts)) {
 result.error = L"URL 格式错误: " + RedactUrlForDisplay(url);
 return result;
 }

 // 严格按调用方配置的超时执行（设置页可分别配置评测/大模型超时），异常小值兜底为 30 秒。
 const DWORD effectiveTimeout = timeoutMs >= 1000 ? timeoutMs : 30000;
 // 整个 HttpPost 调用（含全部重试）共用一个总截止时间：连接、发送、等响应、逐块读取、重试退避
 // 全部计入同一份超时预算，保证用户实际等待的总时长不超过配置值。
 // 只靠 WinHttpSetTimeouts 的分项超时不够：服务端慢慢吐字节时每次读取都会重新等满超时；
 // 每次重试若各自重新计时，最坏会拖到约 3 倍配置值。
 const ULONGLONG totalDeadline = ::GetTickCount64() + static_cast<ULONGLONG>(effectiveTimeout);
 auto remainingMs = [&]() -> DWORD {
  const ULONGLONG now = ::GetTickCount64();
  if (now >= totalDeadline) return 0;
  const ULONGLONG rem = totalDeadline - now;
  const DWORD capped = rem > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<DWORD>(rem);
  return capped == 0 ? 1u : capped;
 };
 // 是否还有足够预算再做一次重试：退避 sleep 之后至少给这次尝试留 1 秒，否则不再重试。
 auto shouldRetry = [&](int attempt, DWORD err) -> bool {
  if (attempt >= 3 || !IsRetryableFailure(err)) return false;
  const ULONGLONG backoff = 600ull * static_cast<ULONGLONG>(attempt);
  return static_cast<ULONGLONG>(remainingMs()) > backoff + 1000ull;
 };

 // 仅在“请求确定尚未发出”的网络层失败上重试；请求发出后的任何失败不重试，
 // 避免大模型请求已被服务端处理并计费、客户端又重复提交。
 for (int attempt = 1; attempt <= 3; ++attempt) {
 result = HttpResponse{};
 try {
 result.url = RedactUrlForDisplay(url);
 HINTERNET hSession = ::WinHttpOpen(L"SpeakCraft/1.0",
 WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
 WINHTTP_NO_PROXY_NAME,
 WINHTTP_NO_PROXY_BYPASS,
 0);
 WinHttpHandleGuard sessionGuard{&hSession};
 if (!hSession) {
 DWORD err = ::GetLastError();
 result.error = L"WinHttpOpen 失败, 错误码 " + std::to_wstring(err);
 if (attempt < 3 && IsRetryableFailure(err) && shouldRetry(attempt, err)) { ::Sleep(600 * attempt); continue; }
 return result;
 }
 // 在 session 上也设置超时，WinHttpConnect 的 DNS/连接阶段才会遵守传入的超时。
 {
  const DWORD sessionBudget = remainingMs();
  if (sessionBudget == 0) {
   result.error = L"发送请求超时（已超过 " + std::to_wstring(effectiveTimeout / 1000) + L" 秒总超时）";
   return result;
  }
  if (!::WinHttpSetTimeouts(hSession, static_cast<int>(sessionBudget), static_cast<int>(sessionBudget),
   static_cast<int>(sessionBudget), static_cast<int>(sessionBudget))) {
   result.error = L"设置网络会话超时失败, 错误码 " + std::to_wstring(::GetLastError());
   return result;
  }
 }

 // WinHTTP 要求 IPv6 字面量在 WinHttpConnect 中带方括号；ParseUrl 内部保存不带括号的 host。
 std::wstring connectHost = parts.host;
 if (connectHost.find(L':') != std::wstring::npos &&
  (connectHost.empty() || connectHost.front() != L'[')) {
  connectHost = L"[" + connectHost + L"]";
 }
 HINTERNET hConnect = ::WinHttpConnect(hSession, connectHost.c_str(), parts.port, 0);
 WinHttpHandleGuard connectGuard{&hConnect};
 if (!hConnect) {
 DWORD err = ::GetLastError();
 result.error = L"WinHttpConnect 失败, 错误码 " + std::to_wstring(err);
 if (attempt < 3 && IsRetryableFailure(err) && shouldRetry(attempt, err)) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 DWORD flags = parts.https ? WINHTTP_FLAG_SECURE : 0;
 HINTERNET hRequest = ::WinHttpOpenRequest(hConnect,
 L"POST",
 parts.path.c_str(),
 nullptr,
 WINHTTP_NO_REFERER,
 WINHTTP_DEFAULT_ACCEPT_TYPES,
 flags);
 WinHttpHandleGuard requestGuard{&hRequest};
 if (!hRequest) {
 DWORD err = ::GetLastError();
 result.error = L"WinHttpOpenRequest 失败, 错误码 " + std::to_wstring(err);
 if (attempt < 3 && IsRetryableFailure(err) && shouldRetry(attempt, err)) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 // 请求/接收超时严格按调用方传入的配置执行；解析、连接、发送也使用同一超时。
 {
  const DWORD requestBudget = remainingMs();
  if (requestBudget == 0) {
   result.error = L"发送请求超时（已超过 " + std::to_wstring(effectiveTimeout / 1000) + L" 秒总超时）";
   return result;
  }
  if (!::WinHttpSetTimeouts(hRequest, static_cast<int>(requestBudget), static_cast<int>(requestBudget),
   static_cast<int>(requestBudget), static_cast<int>(requestBudget))) {
   result.error = L"设置请求超时失败, 错误码 " + std::to_wstring(::GetLastError());
   return result;
  }
 }
 // 每次阻塞调用前把请求超时收紧到总截止时间的剩余预算；返回 false 表示总超时已到（result.error 已填好）。
 auto tightenRequestTimeout = [&](const wchar_t* stage) -> bool {
  const DWORD rem = remainingMs();
  if (rem == 0) {
   result.error = std::wstring(stage) + L"超时（已超过 " +
    std::to_wstring(effectiveTimeout / 1000) + L" 秒总超时）";
   return false;
  }
  if (!::WinHttpSetTimeouts(hRequest,
   static_cast<int>(rem), static_cast<int>(rem), static_cast<int>(rem), static_cast<int>(rem))) {
   result.error = L"收紧请求超时失败, 错误码 " + std::to_wstring(::GetLastError());
   return false;
  }
  return true;
 };

 // 禁止自动跟随重定向：请求携带 Authorization Bearer，POST 重定向还可能变成 GET 或泄露密钥。
 {
  DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
  if (!::WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))) {
   result.error = L"禁用 HTTP 重定向失败, 错误码 " + std::to_wstring(::GetLastError());
   return result;
  }
 }

 // 启用 WinHTTP 自动解压（Win8.1+），防止代理/服务端返回 gzip/deflate 响应时把压缩数据交给 JSON 解析。
 {
  DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_ALL;
  if (!::WinHttpSetOption(hRequest, WINHTTP_OPTION_DECOMPRESSION, &decompression, sizeof(decompression))) {
   result.error = L"启用 HTTP 自动解压失败, 错误码 " + std::to_wstring(::GetLastError());
   return result;
  }
 }

 // 逐个添加调用方提供的请求头；Host 由 WinHTTP 根据连接主机生成，调用方若显式传入则覆盖。
 for (const auto& h : headers) {
 if (!IsValidHttpHeaderName(h.first) || !IsValidHttpHeaderValue(h.second)) {
  result.error = L"请求头不合法：名称含非法字符，或值中包含换行/控制字符";
  return result;
 }
 std::wstring oneHeader = Utf8ToWide(h.first + ": " + h.second);
 DWORD addFlags = WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE;
 if (!::WinHttpAddRequestHeaders(hRequest,
 oneHeader.c_str(),
 static_cast<DWORD>(-1L),
 addFlags)) {
 result.error = L"WinHttpAddRequestHeaders 失败: " + Utf8ToWide(h.first) +
  L", 错误码 " + std::to_wstring(::GetLastError());
 return result;
 }
 }

 if (static_cast<unsigned long long>(body.size()) > 0xFFFFFFFFull) {
 result.error = L"请求体过大，无法发送";
 return result;
 }
 if (requestAttempted) *requestAttempted = true;
 if (!tightenRequestTimeout(L"发送请求")) {
  // 总超时在发送前就已耗尽：请求没有发出，保持 requestMayHaveBeenBilled=false 以便退还额度。
  if (requestAttempted) *requestAttempted = false;
  return result;
 }
 BOOL sent = ::WinHttpSendRequest(hRequest,
 WINHTTP_NO_ADDITIONAL_HEADERS,
 0,
 const_cast<char*>(body.data()),
 static_cast<DWORD>(body.size()),
 static_cast<DWORD>(body.size()),
 0);
 if (!sent) {
 DWORD err = ::GetLastError();
 result.error = L"WinHttpSendRequest 失败, 错误码 " + std::to_wstring(err);
 // 连接阶段失败可重试；明确属于预发送的失败才可视为未计费，其余发送阶段错误（超时/连接中断等）请求可能已到达服务端，按可能计费处理。
 if (attempt < 3 && IsRetryableFailure(err) && shouldRetry(attempt, err)) { ::Sleep(600 * attempt); continue; }
 result.requestMayHaveBeenBilled = !IsPreSendFailure(err);
 return result;
 }
 // 请求已经发出：之后失败服务端可能已经处理并计费，不再重试也不退还本地额度。
 // 必须在任何可能抛异常的后续操作之前设置，保证异常路径也保留计费标记。
 result.requestMayHaveBeenBilled = true;
 if (!tightenRequestTimeout(L"等待响应")) return result;

 BOOL received = ::WinHttpReceiveResponse(hRequest, nullptr);
 if (!received) {
 result.error = L"WinHttpReceiveResponse 失败, 错误码 " + std::to_wstring(::GetLastError());
 return result;
 }

 DWORD status = 0;
 DWORD statusSize = sizeof(status);
 if (!::WinHttpQueryHeaders(hRequest,
 WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
 WINHTTP_HEADER_NAME_BY_INDEX,
 &status,
 &statusSize,
 WINHTTP_NO_HEADER_INDEX)) {
 result.error = L"WinHttpQueryHeaders 失败, 错误码 " + std::to_wstring(::GetLastError());
 return result;
 }
 result.status = status;
 // 仅对明确未进入计费流程的 4xx 拒绝退还额度；5xx/超时/断开/限流等仍按可能计费处理。
 if (IsDefinite4xxNoBilling(status)) result.requestMayHaveBeenBilled = false;

 // 响应体有上限，防止异常服务端返回超大内容耗尽内存。
 DWORD contentLength = 0;
 DWORD contentLengthSize = sizeof(contentLength);
 bool hasContentLength = ::WinHttpQueryHeaders(hRequest,
 WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
 WINHTTP_HEADER_NAME_BY_INDEX,
 &contentLength,
 &contentLengthSize,
 WINHTTP_NO_HEADER_INDEX) != FALSE;
 // Content-Length 只用于提前拒绝超大响应。自动解压后其数值可能仍是压缩前长度，
 // 不能再用它和已解压的 body 比较；读取中断由 WinHttpReadData 失败兜底，截断正文由上层 JSON 解析兜底。
 if (hasContentLength && contentLength > kMaxResponseBytes) {
 result.error = L"响应体过大: " + std::to_wstring(contentLength) + L" 字节";
 return result;
 }

 bool readOk = true;
 DWORD available = 0;
 do {
 // 每次等待/读取前都按总截止时间收紧超时，防止服务端分块慢速返回把总耗时拖过配置的超时值。
 if (!tightenRequestTimeout(L"读取响应")) {
  readOk = false;
  break;
 }
 available = 0;
 if (!::WinHttpQueryDataAvailable(hRequest, &available)) {
 result.error = L"WinHttpQueryDataAvailable 失败, 错误码 " + std::to_wstring(::GetLastError());
 readOk = false;
 break;
 }
 if (available == 0) break;
 const size_t maxBody = kMaxResponseBytes;
 if (result.body.size() >= maxBody) {
  result.error = L"响应体超过上限（16MB），已中止读取";
  readOk = false;
  break;
 }
 const size_t remaining = maxBody - result.body.size();
 // 同时防住 32 位 size_t 下 size + available 的回绕；available 再大也只读剩余额度。
 const DWORD toRead = available > remaining
  ? static_cast<DWORD>(remaining)
  : available;
 if (!tightenRequestTimeout(L"读取响应")) {
  readOk = false;
  break;
 }
 try {
  std::vector<char> chunk(toRead);
  DWORD read = 0;
  if (!::WinHttpReadData(hRequest, chunk.data(), toRead, &read)) {
   result.error = L"WinHttpReadData 失败, 错误码 " + std::to_wstring(::GetLastError());
   readOk = false;
   break;
  }
  if (read == 0)
  {
   result.error = L"读取响应中断（WinHttpReadData 返回 0 字节）";
   readOk = false;
   break;
  }
  result.body.append(chunk.data(), read);
  if (read < toRead && result.body.size() >= maxBody) {
   result.error = L"响应体超过上限（16MB），已中止读取";
   readOk = false;
   break;
  }
 } catch (...) {
  // 请求已经发出，读响应时的内存异常也必须保留 requestMayHaveBeenBilled=true，
  // 不能让异常穿透到 QuotaGuard 触发误退款。
  result.error = L"读取响应时内存分配失败";
  readOk = false;
  break;
 }
 } while (available > 0);

 if (!readOk) return result;

 result.ok = true;
 return result;
 } catch (...) {
 // 发送前异常通常 requestMayHaveBeenBilled=false；发送成功后已在上面设为 true，不要清零。
 result.ok = false;
 if (result.error.empty()) {
  try { result.error = L"网络请求处理异常（内存不足或内部错误）"; } catch (...) {}
 }
 return result;
 }
 }
 // 正常情况下循环内每条路径都会 return；这里是防御性兜底，实际不可达。
 if (result.error.empty()) result.error = L"网络请求失败";
 return result;
}