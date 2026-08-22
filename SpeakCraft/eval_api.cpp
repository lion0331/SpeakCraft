#include "eval_api.h"
#include "config_ini.h"

#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "json.hpp"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "winhttp.lib")

namespace
{
 std::string WideToUtf8(const std::wstring& wstr)
 {
  if (wstr.empty()) return "";
  int sz = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
  if (sz <= 0) return "";
  std::string res(sz, 0);
  WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), &res[0], sz, nullptr, nullptr);
  return res;
 }

 std::wstring Utf8ToWide(const std::string& u8)
 {
  if (u8.empty()) return L"";
  int sz = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), nullptr, 0);
  if (sz <= 0) return L"";
  std::wstring res(sz, 0);
  MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), &res[0], sz);
  return res;
 }

 std::string UrlEncode(const std::string& s)
 {
  std::ostringstream oss;
  oss << std::hex << std::uppercase;
  for (size_t i = 0; i < s.size(); ++i)
  {
   unsigned char c = static_cast<unsigned char>(s[i]);
   if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
   {
    oss << static_cast<char>(c);
   }
   else
   {
    oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
   }
  }
  return oss.str();
 }

 std::string GenerateUuid()
 {
  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<uint32_t> dist;
  char buf[64];
  std::snprintf(buf, sizeof(buf),
                "%08x-%04x-%04x-%04x-%012llx",
                dist(gen),
                dist(gen) & 0xFFFF,
                dist(gen) & 0xFFFF,
                dist(gen) & 0xFFFF,
                (unsigned long long)dist(gen) << 32 | dist(gen));
  return std::string(buf);
 }

 std::string GenerateNonce()
 {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  // 官方要求：随机正整数，最长 10 位。
  std::uniform_int_distribution<uint64_t> dist(1000000000ull, 9999999999ull);
  return std::to_string(dist(gen));
 }

 // BCrypt HMAC‑SHA1
 bool BcryptHmacSha1(const std::string& key, const std::string& data, std::vector<uint8_t>& outHash)
 {
  BCRYPT_ALG_HANDLE hAlg = nullptr;
  BCRYPT_HASH_HANDLE hHash = nullptr;
  ULONG hashObjLen = 0;
  std::vector<uint8_t> hashObjBuf;
  const ULONG hashOutLen = 20;
  outHash.resize(hashOutLen);

  if (BCryptOpenAlgorithmProvider(&hAlg, L"SHA1", nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
   return false;

  BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&hashObjLen, sizeof(hashObjLen), nullptr, 0);
  hashObjBuf.resize(hashObjLen);

  if (BCryptCreateHash(hAlg, &hHash, hashObjBuf.data(), hashObjLen,
                       reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), (ULONG)key.size(), 0) != 0)
  {
   BCryptCloseAlgorithmProvider(hAlg, 0);
   return false;
  }
  BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), (ULONG)data.size(), 0);
  BCryptFinishHash(hHash, outHash.data(), hashOutLen, 0);

  BCryptDestroyHash(hHash);
  BCryptCloseAlgorithmProvider(hAlg, 0);
  return true;
 }

 std::string Base64Encode(const uint8_t* data, size_t len)
 {
  if (len == 0) return "";
  DWORD outLen = 0;
  if (!CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen))
   return "";
  std::string res(outLen, 0);
  if (!CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &res[0], &outLen))
   return "";
  while (!res.empty() && (res.back() == '\0' || res.back() == '\r' || res.back() == '\n'))
   res.pop_back();
  return res;
 }

 std::string HmacSha1Base64(const std::string& key, const std::string& data)
 {
  std::vector<uint8_t> hash;
  if (!BcryptHmacSha1(key, data, hash)) return "";
  return Base64Encode(hash.data(), hash.size());
 }

 using ParamMap = std::map<std::string, std::string>;

 std::string BuildSignSource(const std::string& host, const std::string& path, uint64_t appid, const ParamMap& params)
 {
  std::ostringstream oss;
  oss << host << path << "/" << appid << "?";
  bool first = true;
  for (const auto& p : params)
  {
   if (p.first == "signature") continue;
   if (!first) oss << "&";
   first = false;
   oss << p.first << "=" << p.second;
  }
  return oss.str();
 }

 // 官方文档要求 server_engine_type 必须为字符串枚举值，而不是数字。
 std::string ServerEngineTypeToString(int engineType)
 {
  switch (engineType)
  {
  case 1: return "16k_zh";
  case 2: return "16k_en";
  default: return "16k_en";
  }
 }

 std::string FormatScoreCoeff(double value)
 {
  char buf[32] = {};
  std::snprintf(buf, sizeof(buf), "%.1f", value);
  return buf;
 }

 std::wstring WsHostFromEndpoint(const std::wstring& endpoint)
 {
  std::wstring ep = endpoint;
  if (ep.empty()) ep = L"soe.cloud.tencent.com";

  size_t scheme = ep.find(L"://");
  if (scheme != std::wstring::npos) ep = ep.substr(scheme + 3);

  size_t slash = ep.find(L'/');
  if (slash != std::wstring::npos) ep = ep.substr(0, slash);

  size_t colon = ep.find(L':');
  if (colon != std::wstring::npos) ep = ep.substr(0, colon);

  if (ep.empty()) return L"soe.cloud.tencent.com";

  // 历史版本曾使用 REST API 域名；新版智聆口语评测只支持 WebSocket 域名。
  if (ep == L"soe.tencentcloudapi.com" || ep == L"soe.api.qcloud.com")
   return L"soe.cloud.tencent.com";

  return ep;
 }

 void ParseSentenceInfo(const nlohmann::json& info, EvalResult& r)
 {
  r.accuracy = info.value<double>("PronAccuracy", 0.0);
  r.fluency = info.value<double>("PronFluency", 0.0);
  r.completeness = info.value<double>("PronCompletion", 0.0);
  r.totalScore = info.value<double>("SuggestedScore", 0.0);
  if (r.totalScore <= 0.0) r.totalScore = r.accuracy;

  if (info.contains("Words") && info["Words"].is_array())
  {
   const auto& words = info["Words"];
   for (size_t idx = 0; idx < words.size(); ++idx)
   {
    const auto& wj = words[idx];
    EvalWord ew{};
    ew.word = Utf8ToWide(wj.value<std::string>("Word", ""));
    ew.accuracy = wj.value<double>("PronAccuracy", 0.0);
    ew.fluency = wj.value<double>("PronFluency", 0.0);
    // 官方文档中单词评测结果字段为 Tag；兼容旧字段 MatchTag。
    if (wj.contains("Tag")) ew.matchTag = wj.value<int>("Tag", -1);
    else ew.matchTag = wj.value<int>("MatchTag", -1);
    r.words.push_back(std::move(ew));
   }
  }
 }

 bool ExtractJsonObject(std::string& buffer, std::string& object)
 {
  size_t start = buffer.find('{');
  if (start == std::string::npos) return false;
  if (start > 0) buffer.erase(0, start);

  int depth = 0;
  bool inString = false;
  bool escaped = false;
  for (size_t i = 0; i < buffer.size(); ++i)
  {
   char c = buffer[i];
   if (inString)
   {
    if (escaped) escaped = false;
    else if (c == '\\') escaped = true;
    else if (c == '"') inString = false;
   }
   else
   {
    if (c == '"') inString = true;
    else if (c == '{') ++depth;
    else if (c == '}')
    {
     --depth;
     if (depth == 0)
     {
      object = buffer.substr(0, i + 1);
      buffer.erase(0, i + 1);
      return true;
     }
    }
   }
  }
  return false;
 }

 struct SoeReceiveState
 {
  bool failed = false;
  bool finalSeen = false;
  bool hasResult = false;
  std::wstring error;
  nlohmann::json lastResult;
  std::string lastResultRaw;
 };

 void ProcessSoeMessage(const std::string& text, SoeReceiveState& state)
 {
  try
  {
   auto j = nlohmann::json::parse(text);
   int code = j.value<int>("code", -1);
   if (code != 0)
   {
    state.failed = true;
    std::wstring msg = Utf8ToWide(j.value<std::string>("message", ""));
    state.error = L"评测失败（错误码 " + std::to_wstring(code) + L"）";
    if (!msg.empty()) state.error += L"：" + msg;
    return;
   }

   if (j.contains("result") && !j["result"].is_null())
   {
    if (j["result"].is_object())
    {
     state.lastResult = j["result"];
     // 轻量 JSON 库不提供序列化，因此保留整条消息作为原始返回。
     state.lastResultRaw = text;
     state.hasResult = true;
    }
    else if (j["result"].is_string())
    {
     std::string inner = j["result"].get<std::string>();
     state.lastResultRaw = inner;
     try
     {
      state.lastResult = nlohmann::json::parse(inner);
      state.hasResult = true;
     }
     catch (...)
     {
      // result 本身可能是转义字符串；解析失败时保留原始文本，解析结果置空。
      state.lastResult = nlohmann::json();
      state.hasResult = true;
     }
    }
   }

   if (j.value<int>("final", 0) == 1) state.finalSeen = true;
  }
  catch (...)
  {
   // 忽略无法解析或尚未接收完整的帧。
  }
 }

 std::string ReadResponseBody(HINTERNET hRequest)
 {
  std::string body;
  DWORD available = 0;
  while (::WinHttpQueryDataAvailable(hRequest, &available) && available > 0)
  {
   std::vector<char> chunk(available);
   DWORD read = 0;
   if (!::WinHttpReadData(hRequest, chunk.data(), available, &read) || read == 0) break;
   body.append(chunk.data(), read);
  }
  return body;
 }

 std::wstring BuildHandshakeError(HINTERNET hRequest, DWORD status)
 {
  std::wstring detail = L"HTTP 状态码 " + std::to_wstring(status);
  std::string body = ReadResponseBody(hRequest);
  if (!body.empty())
  {
   try
   {
    auto j = nlohmann::json::parse(body);
    int code = j.value<int>("code", -1);
    std::string msg = j.value<std::string>("message", "");
    detail += L"，错误码 " + std::to_wstring(code);
    if (!msg.empty()) detail += L"：" + Utf8ToWide(msg);
   }
   catch (...)
   {
    detail += L"，响应：" + Utf8ToWide(body.substr(0, 256));
   }
  }
  return L"WebSocket 握手失败（" + detail + L"）";
 }

 EvalResult SoeWebSocketEvaluate(const std::wstring& host,
                                 const std::wstring& pathAndQuery,
                                 const std::vector<uint8_t>& audio,
                                 DWORD timeoutMs)
 {
  EvalResult res;
  HINTERNET hSession = nullptr;
  HINTERNET hConnect = nullptr;
  HINTERNET hRequest = nullptr;
  HINTERNET hWebSocket = nullptr;

  hSession = ::WinHttpOpen(L"SpeakCraft/1.0",
                           WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                           WINHTTP_NO_PROXY_NAME,
                           WINHTTP_NO_PROXY_BYPASS,
                           0);
  if (!hSession)
  {
   res.error = L"WinHttpOpen 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  hConnect = ::WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
  if (!hConnect)
  {
   res.error = L"WinHttpConnect 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  hRequest = ::WinHttpOpenRequest(hConnect,
                                  L"GET",
                                  pathAndQuery.c_str(),
                                  nullptr,
                                  WINHTTP_NO_REFERER,
                                  WINHTTP_DEFAULT_ACCEPT_TYPES,
                                  WINHTTP_FLAG_SECURE);
  if (!hRequest)
  {
   res.error = L"WinHttpOpenRequest 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  ::WinHttpSetTimeouts(hRequest, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

  // 必须先把请求标记为 WebSocket 升级，再发送请求。
  if (!::WinHttpSetOption(hRequest, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0))
  {
   res.error = L"WinHttpSetOption(UPGRADE_TO_WEB_SOCKET) 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  if (!::WinHttpSendRequest(hRequest,
                            WINHTTP_NO_ADDITIONAL_HEADERS,
                            0,
                            nullptr,
                            0,
                            0,
                            0))
  {
   res.error = L"WinHttpSendRequest 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  if (!::WinHttpReceiveResponse(hRequest, nullptr))
  {
   res.error = L"WinHttpReceiveResponse 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  {
   DWORD status = 0;
   DWORD statusSize = sizeof(status);
   if (!::WinHttpQueryHeaders(hRequest,
                              WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX,
                              &status,
                              &statusSize,
                              WINHTTP_NO_HEADER_INDEX))
   {
    res.error = L"WinHttpQueryHeaders 失败，错误码 " + std::to_wstring(::GetLastError());
    goto cleanup;
   }

   if (status != 101)
   {
    res.error = BuildHandshakeError(hRequest, status);
    goto cleanup;
   }
  }

  hWebSocket = ::WinHttpWebSocketCompleteUpgrade(hRequest, 0);
  if (!hWebSocket)
  {
   res.error = L"WinHttpWebSocketCompleteUpgrade 失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  {
   DWORD err = ::WinHttpWebSocketSend(hWebSocket,
                                      WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                      const_cast<uint8_t*>(audio.data()),
                                      static_cast<DWORD>(audio.size()));
   if (err != ERROR_SUCCESS)
   {
    res.error = L"发送音频数据失败，错误码 " + std::to_wstring(err);
    goto cleanup;
   }

   static const char kEndMessage[] = "{\"type\": \"end\"}";
   err = ::WinHttpWebSocketSend(hWebSocket,
                                WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                const_cast<char*>(kEndMessage),
                                static_cast<DWORD>(strlen(kEndMessage)));
   if (err != ERROR_SUCCESS)
   {
    res.error = L"发送结束标识失败，错误码 " + std::to_wstring(err);
    goto cleanup;
   }
  }

  {
   SoeReceiveState rx;
   std::string textBuf;

   for (;;)
   {
    BYTE buf[65536] = {};
    DWORD bytesRead = 0;
    WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
    DWORD err = ::WinHttpWebSocketReceive(hWebSocket, buf, sizeof(buf), &bytesRead, &bufferType);
    if (err != ERROR_SUCCESS)
    {
     // 已拿到结果或最终标记后，服务端主动断开连接视为正常结束。
     if (!rx.finalSeen && !rx.hasResult)
     {
      res.error = L"接收评测结果失败，错误码 " + std::to_wstring(err);
      goto cleanup;
     }
     break;
    }

    if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
     break;

    if (bufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
        bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
    {
     textBuf.append(reinterpret_cast<const char*>(buf), bytesRead);
     std::string message;
     while (ExtractJsonObject(textBuf, message))
     {
      ProcessSoeMessage(message, rx);
      if (rx.failed || rx.finalSeen) break;
     }
     if (rx.failed || rx.finalSeen) break;
    }
    // 官方文档规定服务端只返回 JSON 文本消息；二进制帧直接忽略。
   }

   if (rx.failed)
   {
    res.error = rx.error;
    goto cleanup;
   }

   if (!rx.hasResult)
   {
    res.error = L"未收到评测结果（连接提前关闭）";
    goto cleanup;
   }

   ParseSentenceInfo(rx.lastResult, res);
   res.success = true;
   res.rawJson = rx.lastResultRaw;
  }

cleanup:
  if (hWebSocket)
  {
   ::WinHttpWebSocketClose(hWebSocket, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
   ::WinHttpCloseHandle(hWebSocket);
  }
  if (hRequest) ::WinHttpCloseHandle(hRequest);
  if (hConnect) ::WinHttpCloseHandle(hConnect);
  if (hSession) ::WinHttpCloseHandle(hSession);
  return res;
 }

} // namespace

EvalResult EvaluateSpeech(const EvalConfig& cfg,
                          const std::wstring& appIdStr,
                          const std::wstring& refText,
                          const std::vector<uint8_t>& wavData)
{
 EvalResult res{};

 unsigned long long appId = 0;
 try
 {
  appId = std::stoull(appIdStr);
 }
 catch (...)
 {
  res.error = L"AppId格式错误，必须是数字";
  return res;
 }

 if (wavData.size() <= 44)
 {
  res.error = L"wav音频数据为空或太短";
  return res;
 }
 if (appId == 0)
 {
  res.error = L"AppId不能为空";
  return res;
 }
 if (cfg.secretId.empty() || cfg.secretKey.empty())
 {
  res.error = L"SecretId/SecretKey未配置";
  return res;
 }

 std::string refTextU8 = WideToUtf8(refText);
 std::string voiceId = GenerateUuid();
 uint64_t ts = static_cast<uint64_t>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
 uint64_t expired = ts + 3600; // 官方要求 expired - timestamp 小于 90 天。

 ParamMap params;
 params["secretid"] = WideToUtf8(cfg.secretId);
 params["timestamp"] = std::to_string(ts);
 params["expired"] = std::to_string(expired);
 params["nonce"] = GenerateNonce();
 params["server_engine_type"] = ServerEngineTypeToString(cfg.serverEngineType);
 params["voice_id"] = voiceId;
 params["voice_format"] = "1"; // 1:wav
 params["eval_mode"] = std::to_string(cfg.evalMode);
 params["score_coeff"] = FormatScoreCoeff(1.0);
 params["rec_mode"] = "1"; // 录音模式：一次性发送完整音频
 params["sentence_info_enabled"] = "1"; // 同步返回评测中间/最终结果
 if (!refTextU8.empty()) params["ref_text"] = refTextU8;

 std::wstring hostW = WsHostFromEndpoint(cfg.endpoint);
 std::string host = WideToUtf8(hostW);
 const std::string path = "/soe/api";

 // 生成签名时不对参数做 URL 编码；实际请求时才对 key/value 做 URL 编码。
 std::string signSource = BuildSignSource(host, path, appId, params);
 std::string signatureRaw = HmacSha1Base64(WideToUtf8(cfg.secretKey), signSource);
 if (signatureRaw.empty())
 {
  res.error = L"签名计算失败";
  return res;
 }
 params["signature"] = signatureRaw;

 std::ostringstream qs;
 bool first = true;
 for (const auto& p : params)
 {
  if (!first) qs << "&";
  first = false;
  qs << p.first << "=" << UrlEncode(p.second);
 }

 std::string pathAndQuery = path + "/" + std::to_string(appId) + "?" + qs.str();

 // 录音模式一次发送最长 60 秒音频，评估耗时通常接近音频时长，至少保留 60 秒接收超时。
 DWORD timeout = static_cast<DWORD>((std::max)(cfg.timeoutMs, 60000));

 res = SoeWebSocketEvaluate(hostW, Utf8ToWide(pathAndQuery), wavData, timeout);
 if (!res.success) return res;

 OutputDebugStringA("==== SOE RAW RESULT BEGIN ====\n");
 OutputDebugStringA(res.rawJson.c_str());
 OutputDebugStringA("\n==== SOE RAW RESULT END ====\n");
 return res;
}
