#include "http_winhttp.h"

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <vector>

#pragma comment(lib, "winhttp.lib")

namespace {

std::wstring Utf8ToWide(const std::string& s) {
 if (s.empty()) return L"";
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

bool ParseUrl(const std::wstring& url, UrlParts& parts) {
 size_t schemePos = url.find(L"://");
 size_t hostStart = (schemePos == std::wstring::npos) ? 0 : schemePos + 3;

 std::wstring scheme = (schemePos == std::wstring::npos) ? L"https" : url.substr(0, schemePos);
 parts.https = (scheme == L"https");

 size_t hostEnd = url.find(L'/', hostStart);
 std::wstring hostPort = (hostEnd == std::wstring::npos)
 ? url.substr(hostStart)
 : url.substr(hostStart, hostEnd - hostStart);
 parts.path = (hostEnd == std::wstring::npos) ? L"/" : url.substr(hostEnd);

 size_t colon = hostPort.rfind(L':');
 if (colon != std::wstring::npos) {
 parts.host = LowerWide(hostPort.substr(0, colon));
 parts.port = static_cast<INTERNET_PORT>(_wtoi(hostPort.substr(colon + 1).c_str()));
 if (parts.port == 0) parts.port = parts.https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
 } else {
 parts.host = LowerWide(hostPort);
 parts.port = parts.https ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
 }

 return !parts.host.empty();
}

} // namespace

HttpResponse HttpPost(const std::wstring& url,
 const std::vector<std::pair<std::string, std::string>>& headers,
 const std::string& body,
 DWORD timeoutMs) {
 HttpResponse result;
 UrlParts parts;
 if (!ParseUrl(url, parts)) {
 result.error = L"URL 格式错误: " + url;
 return result;
 }

 // 简单重试：最多 3 次，仅针对网络层失败（HTTP 4xx/5xx 不重试）
 for (int attempt = 1; attempt <= 3; ++attempt) {
 result = HttpResponse{};
 result.url = url;

 HINTERNET hSession = ::WinHttpOpen(L"SpeakCraft/1.0",
 WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
 WINHTTP_NO_PROXY_NAME,
 WINHTTP_NO_PROXY_BYPASS,
 0);
 if (!hSession) {
 result.error = L"WinHttpOpen 失败, 错误码 " + std::to_wstring(::GetLastError());
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 HINTERNET hConnect = ::WinHttpConnect(hSession, parts.host.c_str(), parts.port, 0);
 if (!hConnect) {
 result.error = L"WinHttpConnect 失败, 错误码 " + std::to_wstring(::GetLastError());
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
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
 if (!hRequest) {
 result.error = L"WinHttpOpenRequest 失败, 错误码 " + std::to_wstring(::GetLastError());
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 // 大模型（尤其多模态）生成过程中可能长时间不返回数据，
 // 若接收超时与整体超时相同，容易在生成阶段触发 12002 (ERROR_WINHTTP_TIMEOUT)。
 // 这里保持解析/连接/发送超时不变，单独放宽接收超时。
 DWORD receiveTimeout = (std::max)(timeoutMs, static_cast<DWORD>(120000));
 ::WinHttpSetTimeouts(hRequest, timeoutMs, timeoutMs, timeoutMs, receiveTimeout);

 // 逐个添加调用方提供的请求头；Host 由 WinHTTP 根据连接主机生成。
 for (const auto& h : headers) {
 std::wstring oneHeader = Utf8ToWide(h.first + ": " + h.second);
 DWORD addFlags = (_stricmp(h.first.c_str(), "Host") == 0)
 ? WINHTTP_ADDREQ_FLAG_REPLACE
 : WINHTTP_ADDREQ_FLAG_ADD;
 if (!::WinHttpAddRequestHeaders(hRequest,
 oneHeader.c_str(),
 static_cast<DWORD>(-1L),
 addFlags)) {
 result.error = L"WinHttpAddRequestHeaders 失败: " + Utf8ToWide(h.first) +
  L", 错误码 " + std::to_wstring(::GetLastError());
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 return result;
 }
 }

 BOOL sent = ::WinHttpSendRequest(hRequest,
 WINHTTP_NO_ADDITIONAL_HEADERS,
 0,
 const_cast<char*>(body.data()),
 static_cast<DWORD>(body.size()),
 static_cast<DWORD>(body.size()),
 0);
 if (!sent) {
 result.error = L"WinHttpSendRequest 失败, 错误码 " + std::to_wstring(::GetLastError());
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 BOOL received = ::WinHttpReceiveResponse(hRequest, nullptr);
 if (!received) {
 result.error = L"WinHttpReceiveResponse 失败, 错误码 " + std::to_wstring(::GetLastError());
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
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
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }
 result.status = status;

 // 读取完整响应体；任何读取失败都视为网络层失败，交由重试逻辑处理。
 bool readOk = true;
 DWORD available = 0;
 do {
 available = 0;
 if (!::WinHttpQueryDataAvailable(hRequest, &available)) {
 result.error = L"WinHttpQueryDataAvailable 失败, 错误码 " + std::to_wstring(::GetLastError());
 readOk = false;
 break;
 }
 if (available == 0) break;
 std::vector<char> chunk(available);
 DWORD read = 0;
 if (!::WinHttpReadData(hRequest, chunk.data(), available, &read)) {
 result.error = L"WinHttpReadData 失败, 错误码 " + std::to_wstring(::GetLastError());
 readOk = false;
 break;
 }
 if (read > 0) result.body.append(chunk.data(), read);
 } while (available > 0);

 if (!readOk) {
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 // 若响应带有 Content-Length，校验是否已读取完整；不完整同样按网络失败重试。
 DWORD contentLength = 0;
 DWORD contentLengthSize = sizeof(contentLength);
 if (::WinHttpQueryHeaders(hRequest,
 WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
 WINHTTP_HEADER_NAME_BY_INDEX,
 &contentLength,
 &contentLengthSize,
 WINHTTP_NO_HEADER_INDEX) &&
 result.body.size() < static_cast<size_t>(contentLength)) {
 result.error = L"响应体不完整: 已接收 " + std::to_wstring(result.body.size()) +
  L" 字节, 应为 " + std::to_wstring(contentLength) + L" 字节";
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 if (attempt < 3) { ::Sleep(600 * attempt); continue; }
 return result;
 }

 result.ok = true;
 ::WinHttpCloseHandle(hRequest);
 ::WinHttpCloseHandle(hConnect);
 ::WinHttpCloseHandle(hSession);
 return result;
 }

 result.error = L"网络请求失败";
 return result;
}
