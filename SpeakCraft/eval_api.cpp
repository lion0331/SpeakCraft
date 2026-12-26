#include "eval_api.h"
#include "config_ini.h"
#include "wav_util.h"

#include <windows.h>
#include <mmreg.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <sstream>
#include <string>
#include <utility>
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
  if (wstr.size() > static_cast<size_t>(INT_MAX)) return "";
  int sz = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
  if (sz <= 0) return "";
  std::string res(sz, 0);
  WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), &res[0], sz, nullptr, nullptr);
  return res;
 }

 std::wstring Utf8ToWide(const std::string& u8)
 {
  if (u8.empty()) return L"";
  if (u8.size() > static_cast<size_t>(INT_MAX)) return L"";
  int sz = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), nullptr, 0);
  if (sz <= 0) return L"";
  std::wstring res(sz, 0);
  MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), &res[0], sz);
  return res;
 }

 // 按 UTF-8 字符边界截取前缀，避免把中文等多字节字符从中间切断后变成替换符。
 std::string Utf8Prefix(const std::string& s, size_t maxBytes)
 {
  if (s.size() <= maxBytes) return s;
  size_t n = maxBytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  return s.substr(0, n);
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
  // 使用系统安全随机数生成 RFC 4122 v4 格式 UUID。
  unsigned char b[16] = {};
  if (::BCryptGenRandom(nullptr, b, sizeof(b), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
  {
   std::random_device rd;
   for (auto& x : b) x = static_cast<unsigned char>(rd() & 0xFF);
  }
  b[6] = static_cast<unsigned char>((b[6] & 0x0F) | 0x40); // version 4
  b[8] = static_cast<unsigned char>((b[8] & 0x3F) | 0x80); // variant 10xx
  char buf[64] = {};
  std::snprintf(buf, sizeof(buf),
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return std::string(buf);
 }

 std::string GenerateNonce()
 {
  // 官方要求：随机正整数，最长 10 位。保守限制在 32 位有符号正整数范围内，避免服务端溢出。
  uint32_t v = 0;
  if (::BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&v), sizeof(v),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
  {
   std::random_device rd;
   v = rd();
  }
  v &= 0x7FFFFFFFu;
  if (v == 0) v = 1;
  return std::to_string(v);
 }

 std::wstring HexStatus(const wchar_t* step, LONG status)
 {
  wchar_t buf[128] = {};
  _snwprintf_s(buf, _TRUNCATE, L"%ls 失败（0x%08lX）", step, static_cast<unsigned long>(status));
  return buf;
 }

 // BCrypt HMAC‑SHA1
 bool BcryptHmacSha1(const std::string& key, const std::string& data, std::vector<uint8_t>& outHash, std::wstring* diag)
 {
  if (key.size() > 0xFFFFFFFFull || data.size() > 0xFFFFFFFFull)
  {
   if (diag) *diag = L"HMAC 输入数据过大";
   return false;
  }
  struct AlgGuard {
   BCRYPT_ALG_HANDLE h = nullptr;
   ~AlgGuard() { if (h) ::BCryptCloseAlgorithmProvider(h, 0); }
  } algGuard;
  ULONG hashObjLen = 0;
  ULONG propResult = 0;
  // CNG 要求 pbHashObject 缓冲区在哈希句柄销毁前持续有效；必须声明在 HashGuard 之前，
  // 这样按逆序析构时先销毁哈希句柄，再释放对象缓冲区。
  std::vector<uint8_t> hashObjBuf;
  struct HashGuard {
   BCRYPT_HASH_HANDLE h = nullptr;
   ~HashGuard() { if (h) ::BCryptDestroyHash(h); }
  } hashGuard;
  const ULONG hashOutLen = 20;
  outHash.assign(hashOutLen, 0);

  LONG st = ::BCryptOpenAlgorithmProvider(&algGuard.h, L"SHA1", nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG);
  if (st != 0)
  {
   if (diag) *diag = HexStatus(L"BCryptOpenAlgorithmProvider", st);
   return false;
  }

  bool ok = false;
  do
  {
   // CNG 要求 pcbResult 不能为空，否则返回 STATUS_INVALID_PARAMETER。
   st = ::BCryptGetProperty(algGuard.h, BCRYPT_OBJECT_LENGTH,
                            reinterpret_cast<PUCHAR>(&hashObjLen), sizeof(hashObjLen),
                            &propResult, 0);
   if (st != 0 || hashObjLen == 0 || propResult != sizeof(ULONG))
   {
    if (diag) *diag = st != 0 ? HexStatus(L"BCryptGetProperty", st) : L"BCryptGetProperty 返回异常对象长度";
    break;
   }

   hashObjBuf.resize(hashObjLen);
   st = ::BCryptCreateHash(algGuard.h, &hashGuard.h, hashObjBuf.data(), hashObjLen,
                           reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())),
                           static_cast<ULONG>(key.size()), 0);
   if (st != 0)
   {
    if (diag) *diag = HexStatus(L"BCryptCreateHash", st);
    break;
   }

   st = ::BCryptHashData(hashGuard.h,
                         reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                         static_cast<ULONG>(data.size()), 0);
   if (st != 0)
   {
    if (diag) *diag = HexStatus(L"BCryptHashData", st);
    break;
   }

   st = ::BCryptFinishHash(hashGuard.h, outHash.data(), hashOutLen, 0);
   if (st != 0)
   {
    if (diag) *diag = HexStatus(L"BCryptFinishHash", st);
    break;
   }

   ok = true;
  } while (false);

  return ok;
 }

 std::string Base64Encode(const uint8_t* data, size_t len)
 {
  if (len == 0) return "";
  if (len > 0xFFFFFFFFull) return "";
  DWORD outLen = 0;
  if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen))
   return "";
  std::string res(outLen, 0);
  if (!CryptBinaryToStringA(data, static_cast<DWORD>(len), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &res[0], &outLen))
   return "";
  while (!res.empty() && (res.back() == '\0' || res.back() == '\r' || res.back() == '\n'))
   res.pop_back();
  return res;
 }

 std::string HmacSha1Base64(const std::string& key, const std::string& data, std::wstring* diag = nullptr)
 {
  std::vector<uint8_t> hash;
  if (!BcryptHmacSha1(key, data, hash, diag)) return "";
  std::string encoded = Base64Encode(hash.data(), hash.size());
  if (encoded.empty() && diag) *diag = L"Base64Encode 失败";
  return encoded;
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

 std::wstring WsHostFromEndpoint(const std::wstring& endpoint, INTERNET_PORT* outPort = nullptr,
                                 bool* validOut = nullptr)
 {
  if (outPort) *outPort = INTERNET_DEFAULT_HTTPS_PORT;
  if (validOut) *validOut = true;
  std::wstring ep = endpoint;
  if (ep.empty()) ep = L"soe.cloud.tencent.com";
 
  // 去掉首尾空白，避免手工编辑 INI 时多出的空格进入签名原文。
  size_t b = 0, e = ep.size();
  while (b < e && (ep[b] == L' ' || ep[b] == L'\t' || ep[b] == L'\r' || ep[b] == L'\n')) ++b;
  while (e > b && (ep[e - 1] == L' ' || ep[e - 1] == L'\t' || ep[e - 1] == L'\r' || ep[e - 1] == L'\n')) --e;
  ep = ep.substr(b, e - b);
  if (ep.empty()) ep = L"soe.cloud.tencent.com";

  auto fail = [&]() -> std::wstring {
   if (outPort) *outPort = INTERNET_DEFAULT_HTTPS_PORT;
   if (validOut) *validOut = false;
   return L"soe.cloud.tencent.com";
  };

  size_t scheme = ep.find(L"://");
  if (scheme != std::wstring::npos)
  {
   // 只接受开头处的 https:// 或 wss://；host/path://evil、http://、ws:// 等都不允许，
   // 因为实际连接固定使用 TLS（WINHTTP_FLAG_SECURE），校验的主机必须与连接语义一致。
   if (scheme != 0) return fail();
   std::wstring schemeName = ep.substr(0, scheme);
   for (auto& ch : schemeName)
   {
    if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
   }
   if (schemeName != L"https" && schemeName != L"wss") return fail();
   ep = ep.substr(scheme + 3);
  }

  size_t slash = ep.find_first_of(L"/?#");
  if (slash != std::wstring::npos) ep = ep.substr(0, slash);
  if (ep.empty()) return fail();

  // endpoint 中的 userinfo（user:pass@host）容易造成校验与真实连接主机不一致，直接拒绝。
  if (ep.rfind(L'@') != std::wstring::npos) return fail();

  std::wstring hostPort = ep;
  INTERNET_PORT parsedPort = INTERNET_DEFAULT_HTTPS_PORT;
  auto parsePort = [&parsedPort](const std::wstring& s) -> bool {
   if (s.empty()) return false;
   for (wchar_t c : s)
   {
    if (c < L'0' || c > L'9') return false;
   }
   wchar_t* end = nullptr;
   errno = 0;
   const unsigned long v = std::wcstoul(s.c_str(), &end, 10);
   if (errno != 0 || !end || *end != L'\0' || v == 0 || v > 65535) return false;
   parsedPort = static_cast<INTERNET_PORT>(v);
   return true;
  };
  std::wstring host;
  if (!hostPort.empty() && hostPort.front() == L'[')
  {
   const size_t close = hostPort.find(L']');
   if (close == std::wstring::npos || close <= 1) return fail();
   host = hostPort.substr(1, close - 1);
   if (close + 1 < hostPort.size())
   {
    if (hostPort[close + 1] != L':' || !parsePort(hostPort.substr(close + 2))) return fail();
   }
  }
  else
  {
   const size_t colon = hostPort.rfind(L':');
   if (colon != std::wstring::npos)
   {
    // 未加方括号的 IPv6 字面量（多个冒号）不接受，避免把最后一段误当端口。
    if (hostPort.find(L':') != colon) return fail();
    host = hostPort.substr(0, colon);
    if (!parsePort(hostPort.substr(colon + 1))) return fail();
   }
   else
   {
    host = hostPort;
   }
  }
  if (host.empty()) return fail();
  for (wchar_t ch : host)
  {
   // 与 http_winhttp.cpp 的 ParseUrl 保持一致：拒绝空白、控制字符、反斜杠和 URL 分隔符，
   // 避免 WinHTTP 对主机名的解析与签名原文中的主机不一致。
   if (ch <= 0x20 || ch == 0x7F || ch == L'\\' ||
       std::iswspace(static_cast<wint_t>(ch)) || ch == L'@' || ch == L'[' || ch == L']' ||
       ch == L'/' || ch == L'?' || ch == L'#')
    return fail();
  }
  if (outPort) *outPort = parsedPort;

  // 主机名不区分大小写，统一转小写，保证签名原文与实际连接主机一致。
  for (auto& ch : host)
  {
   if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
  }

  // 历史版本曾使用 REST API 域名；新版智聆口语评测只支持 WebSocket 域名。
  if (host == L"soe.tencentcloudapi.com" || host == L"soe.api.qcloud.com")
  {
   if (outPort) *outPort = INTERNET_DEFAULT_HTTPS_PORT;
   return L"soe.cloud.tencent.com";
  }

  return host;
 }

 double ClampRange(double v, double lo, double hi)
 {
  if (!std::isfinite(v)) return lo;
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
 }

 bool ReadNumber(const nlohmann::json& obj, const char* key, double& out)
 {
  if (!obj.is_object() || !obj.contains(key)) return false;
  const auto& v = obj[key];
  if (v.is_number())
  {
   out = v.get<double>();
   return std::isfinite(out);
  }
  // 兼容部分接口版本把 0~100 分数写成字符串（如 "88.5"）；只接受完整、有限数值，
  // 不接受 "bad"、"88abc"、空串、十六进制等；null/布尔/数组仍判无效。
  if (v.is_string())
  {
   const std::string s = v.get<std::string>();
   size_t b = 0, e = s.size();
   while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
   while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
   if (b == e || e - b > 64) return false;
   // 手工校验十进制数字语法，拒绝十六进制、inf/nan、嵌入 NUL 和任何未消费字符；
   // 不能只依赖 strtod 的结束指针，因为含嵌入 NUL 的字符串会提前截断。
   size_t p = b;
   if (s[p] == '+' || s[p] == '-') ++p;
   // 严格十进制整数部分必须有数字，不允许 ".5"；小数部分也不能为空，不允许 "5."。
   bool hasIntDigit = false;
   while (p < e && s[p] >= '0' && s[p] <= '9') { ++p; hasIntDigit = true; }
   if (!hasIntDigit) return false;
   if (p < e && s[p] == '.')
   {
    ++p;
    bool hasFracDigit = false;
    while (p < e && s[p] >= '0' && s[p] <= '9') { ++p; hasFracDigit = true; }
    if (!hasFracDigit) return false;
   }
   if (p < e && (s[p] == 'e' || s[p] == 'E'))
   {
    ++p;
    if (p < e && (s[p] == '+' || s[p] == '-')) ++p;
    bool hasExpDigit = false;
    while (p < e && s[p] >= '0' && s[p] <= '9') { ++p; hasExpDigit = true; }
    if (!hasExpDigit) return false;
   }
   if (p != e) return false;
   const std::string t(s.data() + b, e - b);
   char* end = nullptr;
   errno = 0;
   const double d = std::strtod(t.c_str(), &end);
   if (errno == ERANGE || !end || end != t.c_str() + t.size() || !std::isfinite(d))
    return false;
   out = d;
   return true;
  }
  return false;
 }

 int ReadIntField(const nlohmann::json& obj, const char* key, int def)
 {
  if (!obj.is_object() || !obj.contains(key)) return def;
  const auto& v = obj[key];
  if (v.is_number())
  {
   const double d = v.get<double>();
   if (!std::isfinite(d) || std::floor(d) != d ||
       d < static_cast<double>(INT_MIN) || d > static_cast<double>(INT_MAX))
    return def;
   return static_cast<int>(d);
  }
  if (v.is_string())
  {
   const std::string s = v.get<std::string>();
   size_t b = 0, e = s.size();
   while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
   while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
   if (b == e || e - b > 32) return def;
   const std::string t = s.substr(b, e - b);
   // 只接受可选正负号加纯数字，不接受十六进制、正号前后空格或空串。
   size_t p = 0;
   if (t[p] == '+' || t[p] == '-') ++p;
   if (p >= t.size()) return def;
   for (; p < t.size(); ++p)
   {
    if (t[p] < '0' || t[p] > '9') return def;
   }
   char* end = nullptr;
   errno = 0;
   const long long n = std::strtoll(t.c_str(), &end, 10);
   if (errno != ERANGE && end && end == t.c_str() + t.size() &&
       n >= INT_MIN && n <= INT_MAX)
    return static_cast<int>(n);
  }
  return def;
 }

 // PronAccuracy / SuggestedScore 为 0~100；PronFluency / PronCompletion 为 0~1。
 // 旧版/中间结果里可能出现 -1 表示无效，这里统一清洗成可显示的 0~100 分数。
 double ReadScore100(const nlohmann::json& obj, const char* key)
 {
  double v = 0.0;
  if (!ReadNumber(obj, key, v) || v < 0.0) return 0.0;
  return ClampRange(v, 0.0, 100.0);
 }

 double ReadUnitScoreAs100(const nlohmann::json& obj, const char* key)
 {
  double v = 0.0;
  if (!ReadNumber(obj, key, v) || v < 0.0) return 0.0;
  if (v <= 1.0) v *= 100.0;
  return ClampRange(v, 0.0, 100.0);
 }

 void ParseSentenceInfo(const nlohmann::json& info, EvalResult& r)
 {
  r.accuracy = ReadScore100(info, "PronAccuracy");
  r.fluency = ReadUnitScoreAs100(info, "PronFluency");
  r.completeness = ReadUnitScoreAs100(info, "PronCompletion");

  double suggested = 0.0;
  if (ReadNumber(info, "SuggestedScore", suggested) && suggested >= 0.0)
   r.totalScore = ClampRange(suggested, 0.0, 100.0);
  else
   r.totalScore = r.accuracy; // 字段缺失或为 -1 时才回退；合法的 0 分保留
  r.words.clear();

  if (info.contains("Words") && info["Words"].is_array())
  {
   const auto& words = info["Words"];
   for (size_t idx = 0; idx < words.size(); ++idx)
   {
    const auto& wj = words[idx];
    if (!wj.is_object()) continue;
    EvalWord ew{};
    std::string wordU8;
    if (wj.contains("Word"))
    {
     const auto& w = wj["Word"];
     if (w.is_string()) wordU8 = w.get<std::string>();
     else if (w.is_number()) wordU8 = w.get<std::string>(); // get<string> 会把数字转成文本
    }
    ew.word = Utf8ToWide(wordU8);
    double acc = 0.0;
    ew.accuracy = ReadNumber(wj, "PronAccuracy", acc) && acc >= 0.0
     ? ClampRange(acc, 0.0, 100.0) : 0.0;
    double flu = 0.0;
    ew.fluency = ReadNumber(wj, "PronFluency", flu) && flu >= 0.0
     ? (flu <= 1.0 ? flu : ClampRange(flu / 100.0, 0.0, 1.0)) : 0.0;
    // 官方文档中单词评测结果字段为 Tag；兼容旧字段 MatchTag。
    if (wj.contains("Tag")) ew.matchTag = ReadIntField(wj, "Tag", -1);
    else ew.matchTag = ReadIntField(wj, "MatchTag", -1);
    r.words.push_back(std::move(ew));
   }
  }
 }

 // 空对象 {}、字段值为 null/字符串/数组等无效类型，都不能当成 0 分成功结果。
 bool HasScoringFields(const nlohmann::json& obj)
 {
  if (!obj.is_object()) return false;
  static const char* const kScoreFields[] = {
   "PronAccuracy", "PronFluency", "PronCompletion", "SuggestedScore"
  };
  for (const char* key : kScoreFields)
  {
   double v = 0.0;
   if (ReadNumber(obj, key, v)) return true;
  }
  if (!obj.contains("Words")) return false;
  const auto& words = obj["Words"];
  if (!words.is_array() || words.size() == 0) return false;
  for (size_t i = 0; i < words.size(); ++i)
  {
   const auto& w = words[i];
   if (!w.is_object()) continue;
   double v = 0.0;
   if (ReadNumber(w, "PronAccuracy", v) || ReadNumber(w, "PronFluency", v) ||
       ReadNumber(w, "PronCompletion", v) || ReadNumber(w, "SuggestedScore", v))
    return true;
  }
  return false;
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
  bool okSeen = false;
  bool finalSeen = false;
  bool hasResult = false;
  bool resultParseError = false;
  std::wstring error;
  nlohmann::json lastResult;
  std::string lastResultRaw;
 };

 constexpr size_t kMaxSoeBufferBytes = 16u * 1024u * 1024u; // 单次评测未消费文本上限 16MB（长句逐词结果更大）

 // 旧版智聆 WebSocket 的 result 字符串是 "{SuggestedScore:-0.36 Words:[{Word:窗 Tag:0}]}"
 // 这种非标准“类 JSON”文本（键无引号、无逗号）。这里把它规范化为标准 JSON，
 // 以便复用项目内的严格 JSON 解析器；规范化失败则返回 false。
 class LooseSoeJson
 {
 public:
  explicit LooseSoeJson(const std::string& text) : s_(text) {}

  bool Normalize(std::string& out)
  {
   out.clear();
   SkipWs();
   if (!ParseValue(out, 0)) return false;
   SkipWs();
   return i_ == s_.size() && !out.empty() && out[0] == '{';
  }

 private:
  const std::string& s_;
  size_t i_ = 0;

  void SkipWs()
  {
   while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n')) ++i_;
  }

  bool ParseValue(std::string& out, int depth)
  {
   if (depth > 64 || i_ >= s_.size()) return false;
   const char c = s_[i_];
   if (c == '{') return ParseObject(out, depth + 1);
   if (c == '[') return ParseArray(out, depth + 1);
   if (c == '"') return CopyQuoted(out);
   return ParseBare(out);
  }

  bool CopyQuoted(std::string& out)
  {
   if (i_ >= s_.size() || s_[i_] != '"') return false;
   const size_t start = i_++;
   bool escaped = false;
   while (i_ < s_.size())
   {
    const char c = s_[i_++];
    if (escaped) { escaped = false; continue; }
    if (c == '\\') { escaped = true; continue; }
    if (c == '"') { out.append(s_, start, i_ - start); return true; }
   }
   return false;
  }

  bool ParseBare(std::string& out)
  {
   const size_t start = i_;
   while (i_ < s_.size())
   {
    const char c = s_[i_];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == '}' || c == ']') break;
    ++i_;
   }
   if (i_ == start) return false;
   const std::string token = s_.substr(start, i_ - start);
   if (token == "true" || token == "false" || token == "null" || IsStrictJsonNumber(token))
   {
    out += token;
    return true;
   }
   out += '"';
   out += nlohmann::json::escape(token);
   out += '"';
   return true;
  }

  // 只把严格合法的 JSON 数字原样写出；strtod 会接受 +1、.5、01、0x10 等非标准写法。
  static bool IsStrictJsonNumber(const std::string& t)
  {
   size_t p = 0;
   auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
   if (p < t.size() && t[p] == '-') ++p;
   if (p >= t.size()) return false;
   if (t[p] == '0')
   {
    ++p;
   }
   else if (t[p] >= '1' && t[p] <= '9')
   {
    while (p < t.size() && isDigit(t[p])) ++p;
   }
   else
   {
    return false;
   }
   if (p < t.size() && t[p] == '.')
   {
    ++p;
    if (p >= t.size() || !isDigit(t[p])) return false;
    while (p < t.size() && isDigit(t[p])) ++p;
   }
   if (p < t.size() && (t[p] == 'e' || t[p] == 'E'))
   {
    ++p;
    if (p < t.size() && (t[p] == '+' || t[p] == '-')) ++p;
    if (p >= t.size() || !isDigit(t[p])) return false;
    while (p < t.size() && isDigit(t[p])) ++p;
   }
   return p == t.size();
  }

  // 旧版非标准格式里只有已知字段名才可能是“下一条 key”；
  // 仅凭首字母大写会把 `{Text: Foo:Bar Tag:0}` / `{Path: C:\tmp Tag:0}` 里的值误拆。
  static bool IsKnownLooseKey(const std::string& token)
  {
   static const char* const kKnownKeys[] = {
    "SuggestedScore", "PronAccuracy", "PronFluency", "PronCompletion",
    "Words", "Word", "Tag", "MatchTag", "Mbtm", "ReferenceWord",
    "PhoneInfo", "Phone", "Stress", "Tone", "Valid", "RefTone", "HypTone",
    "SentenceId", "Sentence", "Result", "Code", "Message", "Error", "Final",
    "Wav", "Voice", "Speed", "Volume", "SessionId", "TaskId", "State"
   };
   for (const char* key : kKnownKeys)
   {
    if (token == key) return true;
   }
   return false;
  }

  bool ParseObject(std::string& out, int depth)
  {
   if (i_ >= s_.size() || s_[i_] != '{') return false;
   ++i_;
   out += '{';
   bool first = true;
   for (;;)
   {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n' || s_[i_] == ',')) ++i_;
    if (i_ >= s_.size()) return false;
    if (s_[i_] == '}') { ++i_; out += '}'; return true; }

    std::string key;
    if (s_[i_] == '"')
    {
     if (!CopyQuoted(key)) return false;
    }
    else
    {
     const size_t kstart = i_;
     while (i_ < s_.size() && s_[i_] != ':' && s_[i_] != ' ' && s_[i_] != '\t' && s_[i_] != '\r' && s_[i_] != '\n') ++i_;
     key = s_.substr(kstart, i_ - kstart);
     if (key.empty()) return false;
     key = std::string("\"") + nlohmann::json::escape(key) + "\"";
    }
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t')) ++i_;
    if (i_ >= s_.size() || s_[i_] != ':') return false;
    ++i_;

    if (!first) out += ',';
    first = false;
    out += key;
    out += ':';

    // 该非标准格式里 "Key: 下一个Key:..." 表示空字符串值（冒号后紧跟空白）。
    // 但标准写法 `"Key": "value"` / `Key: -0.36` 也可能带空格，需要向前判断：
    // 空白后如果已经是下一个 key（或对象/数组结束符）才按空字符串处理。
    if (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n'))
    {
     size_t p = i_;
     while (p < s_.size() && (s_[p] == ' ' || s_[p] == '\t' || s_[p] == '\r' || s_[p] == '\n')) ++p;
     bool nextIsKey = false;
     if (p >= s_.size() || s_[p] == '}' || s_[p] == ']' || s_[p] == ',')
     {
      nextIsKey = true;
     }
     else if (s_[p] == '{' || s_[p] == '[')
     {
      // 冒号后带空白的嵌套对象/数组是值，不是下一个 key（如 `Tone: {Valid:false}`）。
      nextIsKey = false;
     }
     else if (s_[p] == '"')
     {
      size_t q = p + 1;
      bool esc = false;
      while (q < s_.size())
      {
       char ch = s_[q++];
       if (esc) { esc = false; continue; }
       if (ch == '\\') { esc = true; continue; }
       if (ch == '"') break;
      }
      while (q < s_.size() && (s_[q] == ' ' || s_[q] == '\t')) ++q;
      nextIsKey = q < s_.size() && s_[q] == ':';
     }
     else if (std::isalpha(static_cast<unsigned char>(s_[p])) || s_[p] == '_')
     {
      size_t q = p;
      while (q < s_.size() && (std::isalnum(static_cast<unsigned char>(s_[q])) || s_[q] == '_' || s_[q] == '-'))
       ++q;
      if (q + 2 < s_.size() && s_[q] == ':' && s_[q + 1] == '/' && s_[q + 2] == '/')
      {
       // "https://..." 这类带协议头的裸字符串值，不能把冒号前的前缀误判成下一个 key。
       nextIsKey = false;
      }
      else
      {
       // 旧版非标准 result 的字段名通常是 PascalCase（Word/Tag/PronAccuracy 等），
       // 但仅凭首字母无法安全区分 `Text: Foo:Bar` 这样的带冒号值；只对已知 SOE 字段名
       // 或下划线开头的内部字段按“空值 + 下一条 key”处理。
       const bool keyLike = s_[p] == '_' || IsKnownLooseKey(s_.substr(p, q - p));
       if (keyLike)
       {
        while (q < s_.size() && (s_[q] == ' ' || s_[q] == '\t')) ++q;
        nextIsKey = q < s_.size() && s_[q] == ':';
       }
       else
       {
        nextIsKey = false;
       }
      }
     }
     else
     {
      // 数字、负号等开头的 token 是值，不可能是下一条裸 key。
      nextIsKey = false;
     }
     if (nextIsKey)
     {
      out += "\"\"";
      continue;
     }
     // 不是下一个 key：跳过空白后按真实值解析（支持 `Key: -0.36` / `"Key": "value"`）。
     i_ = p;
    }
    if (!ParseValue(out, depth)) return false;
   }
  }

  bool ParseArray(std::string& out, int depth)
  {
   if (i_ >= s_.size() || s_[i_] != '[') return false;
   ++i_;
   out += '[';
   bool first = true;
   for (;;)
   {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\r' || s_[i_] == '\n' || s_[i_] == ',')) ++i_;
    if (i_ >= s_.size()) return false;
    if (s_[i_] == ']') { ++i_; out += ']'; return true; }
    if (!first) out += ',';
    first = false;
    if (!ParseValue(out, depth)) return false;
   }
  }
 };

 void ProcessSoeMessage(const std::string& text, SoeReceiveState& state)
 {
  try
  {
   auto j = nlohmann::json::parse(text);
   if (!j.is_object()) return;

   int finalFlag = 0;
   if (j.contains("final") && j["final"].is_boolean())
    finalFlag = j["final"].get<bool>() ? 1 : 0;
   else
    finalFlag = ReadIntField(j, "final", 0);
   const bool hasExplicitCode = j.contains("code") && !j["code"].is_null();
   bool hasMessageText = false;
   if (j.contains("message") && j["message"].is_string())
   {
    const std::string msg = j["message"].get<std::string>();
    hasMessageText = msg.find_first_not_of(" \t\r\n") != std::string::npos;
   }

   // 官方消息通常带 code，但兼容帧可能省略 code 或把数字写成字符串；
   // 只有明确存在且非 0 的 code 才表示错误。
   if (hasExplicitCode)
   {
    int code = ReadIntField(j, "code", -2);
    if (code == -2)
    {
     state.failed = true;
     state.error = L"评测失败：服务端返回了无法识别的状态码";
     return;
    }
    if (code != 0)
    {
     state.failed = true;
     std::wstring msg;
     if (j.contains("message") && j["message"].is_string())
      msg = Utf8ToWide(j["message"].get<std::string>());
     state.error = L"评测失败（错误码 " + std::to_wstring(code) + L"）";
     if (!msg.empty()) state.error += L"：" + msg;
     return;
    }
   }

   bool parsedResultThisFrame = false;
   bool frameResultError = false;
   if (j.contains("result") && !j["result"].is_null())
   {
    if (j["result"].is_object() && HasScoringFields(j["result"]))
    {
     state.lastResult = j["result"];
     // 轻量 JSON 库不提供序列化，因此保留整条消息作为原始返回。
     state.lastResultRaw = text;
     state.hasResult = true;
     state.resultParseError = false;
     state.error.clear();
     parsedResultThisFrame = true;
    }
    else if (j["result"].is_object())
    {
     // result={} 或没有任何评分字段的对象不是有效评测结果，不能当成成功 0 分。
     // 与字符串分支一致：有此前有效结果时，孤立坏中间帧不覆盖它；最终帧显式带坏 result 时必须清空。
     state.error = L"评测结果为空或缺少有效评分字段";
     frameResultError = true;
     if (finalFlag == 1 || !state.hasResult)
     {
      state.resultParseError = true;
      if (finalFlag == 1)
      {
       state.hasResult = false;
       state.lastResult = nlohmann::json();
       state.lastResultRaw.clear();
      }
     }
    }
    else if (j["result"].is_string())
    {
     std::string inner = j["result"].get<std::string>();
     // 中间帧可能携带空 result，先忽略，继续等待最终结果。
     const size_t firstNonWs = inner.find_first_not_of(" \t\r\n");
     if (firstNonWs != std::string::npos)
     {
      bool parsed = false;
      std::string normalized;
      nlohmann::json parsedResult;
      try
      {
       parsedResult = nlohmann::json::parse(inner);
       parsed = true;
       normalized = inner;
      }
      catch (const std::bad_alloc&)
      {
       throw; // 内存不足不是“JSON 格式错误”，交给外层按内部错误处理
      }
      catch (...)
      {
       // 兼容旧版服务端返回的非标准类 JSON 文本。
       try
       {
        std::string loose;
        if (LooseSoeJson(inner).Normalize(loose))
        {
         parsedResult = nlohmann::json::parse(loose);
         parsed = true;
         normalized = std::move(loose);
        }
       }
       catch (const std::bad_alloc&)
       {
        throw;
       }
       catch (...)
       {
        parsed = false;
       }
      }
      if (!parsed || !parsedResult.is_object() || !HasScoringFields(parsedResult))
      {
       // 单个异常中间帧不应覆盖此前已经拿到的有效结果；但当前是 final=1 且显式带坏 result 时，
       // 必须清空旧结果，不能让之前中间帧的分数冒充最终结果。
       state.error = L"评测结果解析失败（result 不是合法评测 JSON）";
       frameResultError = true;
       if (finalFlag == 1 || !state.hasResult)
       {
        state.resultParseError = true;
        if (finalFlag == 1)
        {
         state.hasResult = false;
         state.lastResult = nlohmann::json();
         state.lastResultRaw.clear();
        }
       }
      }
      else
      {
       state.lastResult = std::move(parsedResult);
       state.lastResultRaw = normalized;
       state.hasResult = true;
       state.resultParseError = false;
       state.error.clear();
       parsedResultThisFrame = true;
      }
     }
    }
    else
    {
     state.error = L"评测结果格式异常（result 不是对象或字符串）";
     frameResultError = true;
     if (finalFlag == 1 || !state.hasResult)
     {
      state.resultParseError = true;
      if (finalFlag == 1)
      {
       state.hasResult = false;
       state.lastResult = nlohmann::json();
       state.lastResultRaw.clear();
      }
     }
    }
   }

   if (finalFlag == 1)
   {
    state.finalSeen = true;
    // 腾讯智聆官方 WebSocket 文档中的最终帧示例是 {"code":0,"message":"success",...,"final":1}，
    // 结果在之前的中间帧里。因此：
    //   - final 帧自己带有效 result：已解析成功；
    //   - final 帧不带 result/null/空串：只要此前有有效结果且没有更新的解析错误，就保留该结果；
    //   - final 帧显式带坏 result（如 {}、缺评分字段、非 JSON 字符串）：清掉旧结果并报错；
    //   - 从头到尾都没拿到有效结果：仍判“最终帧未返回有效评测结果”。
    if (!parsedResultThisFrame)
    {
     if (frameResultError)
     {
      state.hasResult = false;
      state.lastResult = nlohmann::json();
      state.lastResultRaw.clear();
      state.resultParseError = true; // 具体错误由上面的 result 类型分支保留
     }
     else if (!state.hasResult || state.resultParseError)
     {
      state.hasResult = false;
      state.lastResult = nlohmann::json();
      state.lastResultRaw.clear();
      state.resultParseError = true;
      state.error = L"评测最终帧未返回有效评测结果";
     }
     else
     {
      state.resultParseError = false;
      state.error.clear();
     }
    }
   }

   // 只有明确 code、明确 message 文本、或实际评测结果字段才算服务端有效响应；
   // 无关 JSON 对象（例如 {"foo":1}）不能用来提前结束握手并开始发送音频。
   if (hasExplicitCode || hasMessageText || parsedResultThisFrame || finalFlag == 1)
   {
    state.okSeen = true;
   }
  }
  catch (const std::bad_alloc&)
  {
   // 内存不足属于内部错误，不能伪装成 JSON 解析失败继续等待后续帧。
   state.failed = true;
   state.error = L"评测结果解析失败：内存不足";
  }
  catch (...)
  {
   // 记录损坏帧，后续若始终没有合法 result，用户能看到更具体的解析错误；若后面还有合法帧会覆盖该标记。
   // 已经拿到有效结果时，单个无法解析的中间帧不覆盖它；最终帧显式带坏 result 的分支仍会清空旧结果。
   if (!state.hasResult)
   {
    state.resultParseError = true;
    state.error = L"评测结果解析失败（服务端返回了无法解析的 JSON 帧）";
   }
  }
 }

 std::string ReadResponseBody(HINTERNET hRequest)
 {
  constexpr size_t kMaxErrorBodyBytes = 1024u * 1024u; // 错误响应体上限 1MB
  std::string body;
  DWORD available = 0;
  while (::WinHttpQueryDataAvailable(hRequest, &available) && available > 0)
  {
   const size_t remaining = body.size() < kMaxErrorBodyBytes ? kMaxErrorBodyBytes - body.size() : 0;
   if (remaining == 0) break;
   const DWORD toRead = available < remaining ? available : static_cast<DWORD>(remaining);
   std::vector<char> chunk(toRead);
   DWORD read = 0;
   if (!::WinHttpReadData(hRequest, chunk.data(), toRead, &read) || read == 0) break;
   body.append(chunk.data(), read);
   // WinHttpReadData 允许返回小于请求长度的短读，继续循环查询剩余数据，不能当作流结束。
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
    int code = ReadIntField(j, "code", -1);
    std::string msg;
    if (j.contains("message") && j["message"].is_string()) msg = j["message"].get<std::string>();
    detail += L"，错误码 " + std::to_wstring(code);
    if (!msg.empty()) detail += L"：" + Utf8ToWide(msg);
   }
   catch (...)
   {
    detail += L"，响应：" + Utf8ToWide(Utf8Prefix(body, 256));
   }
  }
  return L"WebSocket 握手失败（" + detail + L"）";
 }

 // 异常展开时也保证关闭 WinHTTP 句柄；析构顺序按“先 WebSocket、再 request/connect/session”。
 // WinHTTP WebSocket 关闭帧的 payload 按 RFC 6455：前 2 字节为网络字节序关闭码，其后为 UTF-8 原因。
std::wstring DescribeWebSocketCloseBuffer(const BYTE* data, DWORD bytesRead)
{
 if (!data || bytesRead == 0) return L"";
 std::wstring detail;
 if (bytesRead >= 2)
 {
  const unsigned code = (static_cast<unsigned>(data[0]) << 8) | static_cast<unsigned>(data[1]);
  detail = L"关闭码 " + std::to_wstring(code);
 }
 if (bytesRead > 2)
 {
  const std::string reasonRaw(reinterpret_cast<const char*>(data + 2),
                              static_cast<size_t>(bytesRead - 2));
  std::string reason = Utf8Prefix(reasonRaw, 512);
  size_t b = 0, e = reason.size();
  while (b < e && (reason[b] == ' ' || reason[b] == '\t' || reason[b] == '\r' || reason[b] == '\n')) ++b;
  while (e > b && (reason[e - 1] == ' ' || reason[e - 1] == '\t' || reason[e - 1] == '\r' || reason[e - 1] == '\n')) --e;
  if (e > b)
  {
   std::wstring reasonW = Utf8ToWide(reason.substr(b, e - b));
   for (auto& ch : reasonW)
   {
    if (ch < 0x20 || ch == 0x7F) ch = L' ';
   }
   if (reasonW.find_first_not_of(L' ') != std::wstring::npos)
   {
    if (!detail.empty()) detail += L"，";
    detail += L"原因：" + reasonW;
   }
  }
 }
 return detail;
}

struct WinHttpHandleGuard
 {
  HINTERNET* handle = nullptr;
  bool webSocket = false;
  bool sendClose = true;
  ~WinHttpHandleGuard()
  {
   if (!handle || !*handle) return;
   if (webSocket && sendClose)
    ::WinHttpWebSocketClose(*handle, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, nullptr, 0);
   ::WinHttpCloseHandle(*handle);
   *handle = nullptr;
  }
 };

 // 同步执行一次完整的 SOE WebSocket 评测会话。只由 SoeWebSocketEvaluate 启动的工作线程调用：
 // 阻塞的 WinHttpWebSocketReceive 无法被外部安全打断，硬超时由外层等待逻辑放弃等待来保证。
 EvalResult SoeWebSocketEvaluateImpl(const std::wstring& host,
                                     const std::wstring& pathAndQuery,
                                     const std::vector<uint8_t>& audio,
                                     DWORD timeoutMs,
                                     INTERNET_PORT port,
                                     std::atomic<bool>& mayHaveBeenBilledOut)
 {
  EvalResult res;
  mayHaveBeenBilledOut = false;
  HINTERNET hSession = nullptr;
  HINTERNET hConnect = nullptr;
  HINTERNET hRequest = nullptr;
  HINTERNET hWebSocket = nullptr;
  // 按声明逆序析构：webSocketGuard -> requestGuard -> connectGuard -> sessionGuard。
  WinHttpHandleGuard sessionGuard{&hSession, false};
  WinHttpHandleGuard connectGuard{&hConnect, false};
  WinHttpHandleGuard requestGuard{&hRequest, false};
  WinHttpHandleGuard webSocketGuard{&hWebSocket, true};
  SoeReceiveState rx; // 提前声明，避免 goto cleanup 跳过带非平凡构造的局部对象
  std::string pendingText; // 握手阶段已收到但尚未拼成完整 JSON 的后续文本
  const ULONGLONG totalDeadline = ::GetTickCount64() +
   static_cast<ULONGLONG>(timeoutMs > 0 ? timeoutMs : 60000);
  auto remainingRecvTimeoutMs = [&]() -> DWORD {
   const ULONGLONG now = ::GetTickCount64();
   if (now >= totalDeadline) return 0;
   const ULONGLONG rem = totalDeadline - now;
   const DWORD capped = rem > 0x7FFFFFFFu ? 0x7FFFFFFFu : static_cast<DWORD>(rem);
   return capped == 0 ? 1u : capped;
  };
  // 每次阻塞接收前检查总截止时间。注意：实测 WinHTTP 不会把 WinHttpSetTimeouts 的接收超时
  // 应用到升级后的阻塞 WinHttpWebSocketReceive（WebSocket 句柄也不支持 WINHTTP_OPTION_RECEIVE_TIMEOUT），
  // 因此这里只能约束“两次接收之间”的耗时；单次接收卡死的硬超时由外层 SoeWebSocketEvaluate
  // 的工作线程等待机制兜底。
  auto applyRemainingTimeout = [&]() -> bool {
   const DWORD rem = remainingRecvTimeoutMs();
   if (rem == 0)
   {
    webSocketGuard.sendClose = false; // 已到总截止时间，清理时不再等待关闭握手
    if (res.error.empty()) res.error = L"评测超时，已到总截止时间";
    return false;
   }
   return true;
  };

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

  // DNS 解析和 TCP/TLS 连接发生在 WinHttpConnect，必须先在 session 上设置超时；
  // 只在 hRequest 上设置只能约束连接建立之后的请求收发。
  if (!::WinHttpSetTimeouts(hSession, timeoutMs, timeoutMs, timeoutMs, timeoutMs))
  {
   res.error = L"设置网络超时失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  // WinHTTP 要求 IPv6 字面量在 WinHttpConnect 中带方括号；签名原文在 EvaluateSpeech 中也使用带方括号形式。
  hConnect = ::WinHttpConnect(hSession,
                               (host.find(L':') != std::wstring::npos &&
                                (host.empty() || host.front() != L'['))
                                ? (L"[" + host + L"]").c_str()
                                : host.c_str(),
                               port != 0 ? port : INTERNET_DEFAULT_HTTPS_PORT, 0);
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

  if (!::WinHttpSetTimeouts(hRequest, timeoutMs, timeoutMs, timeoutMs, timeoutMs))
  {
   res.error = L"设置请求超时失败，错误码 " + std::to_wstring(::GetLastError());
   goto cleanup;
  }

  // WebSocket 握手不应自动跟随重定向。
  {
   DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
   if (!::WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy)))
   {
    res.error = L"禁用 HTTP 重定向失败，错误码 " + std::to_wstring(::GetLastError());
    goto cleanup;
   }
  }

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
  // 升级成功后原请求句柄即失效（文档要求不再使用），立即关闭，不再拖到 cleanup。
  ::WinHttpCloseHandle(hRequest);
  hRequest = nullptr;
  // 失败/异常清理路径会由句柄守卫发送关闭帧并等待对端响应；
  // 收紧 WebSocket 关闭超时，避免默认约 10 秒的等待拖慢错误返回、超出评测总超时。
  // 若系统不支持设置该选项，则清理时不再主动发送关闭帧，避免回退到默认长等待。
  {
   DWORD closeTimeoutMs = 1000;
   webSocketGuard.sendClose =
    ::WinHttpSetOption(hWebSocket, WINHTTP_OPTION_WEB_SOCKET_CLOSE_TIMEOUT,
                       &closeTimeoutMs, sizeof(closeTimeoutMs)) != FALSE;
  }

  // 升级成功后服务端会先返回一条 JSON 握手响应：
  // {"code":0,"message":"success",...} 表示鉴权通过；鉴权/参数失败时返回非 0 code
  // 并主动断开连接。必须先读取这条响应再发送音频，否则服务端关闭连接会被误报为
  // “发送音频数据失败，错误码 12030”，真正原因（如 4002 密钥不存在）被掩盖。
  {
   SoeReceiveState hs;
   std::string handshakeText;
   std::wstring handshakeCloseDetail;
   std::vector<BYTE> recvBuf(8192);
   while (!hs.failed && !hs.okSeen && !hs.hasResult && !hs.finalSeen)
   {
    if (::GetTickCount64() >= totalDeadline)
    {
     webSocketGuard.sendClose = false;
     res.error = L"评测握手超时，未在设定总时长内收到服务端确认";
     goto cleanup;
    }
    DWORD bytesRead = 0;
    WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
    DWORD err = ERROR_SUCCESS;
    for (;;)
    {
     if (!applyRemainingTimeout()) goto cleanup;
     bytesRead = 0;
     bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
     err = ::WinHttpWebSocketReceive(hWebSocket, recvBuf.data(),
                                     static_cast<DWORD>(recvBuf.size()), &bytesRead, &bufferType);
     if (err == ERROR_INSUFFICIENT_BUFFER && recvBuf.size() < kMaxSoeBufferBytes)
     {
      // 单帧超过当前缓冲区时扩大后重试，避免把长握手/错误消息误判为网络失败。
      const size_t doubledSize = recvBuf.size() * 2;
      const size_t nextSize = doubledSize < kMaxSoeBufferBytes ? doubledSize : kMaxSoeBufferBytes;
      if (nextSize <= recvBuf.size()) break;
      try { recvBuf.resize(nextSize); } catch (...) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
      continue;
     }
     break;
    }
    if (err != ERROR_SUCCESS)
    {
     webSocketGuard.sendClose = false;
     res.error = L"读取握手响应失败，错误码 " + std::to_wstring(err);
     goto cleanup;
    }
    if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
    {
     // 对端已主动关闭，守卫无需再发送关闭帧等待握手完成。
     webSocketGuard.sendClose = false;
     // 连接在握手响应前被关闭；记录关闭码/原因，若此前已解析到错误信息，下面统一返回。
     handshakeCloseDetail = DescribeWebSocketCloseBuffer(recvBuf.data(), bytesRead);
     break;
    }
    if (bufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
        bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
    {
     handshakeText.append(reinterpret_cast<const char*>(recvBuf.data()), bytesRead);
     if (handshakeText.size() > kMaxSoeBufferBytes)
     {
      webSocketGuard.sendClose = false;
      res.error = L"评测握手响应数据过大，已中止";
      goto cleanup;
     }
     std::string message;
     while (ExtractJsonObject(handshakeText, message))
     {
      ProcessSoeMessage(message, hs);
      if (hs.failed || hs.okSeen || hs.hasResult || hs.finalSeen) break;
     }
    }
   }
   if (hs.failed)
   {
    res.error = hs.error;
    goto cleanup;
   }
   if (!hs.okSeen && !hs.hasResult && !hs.finalSeen)
   {
    res.error = L"WebSocket 握手未收到服务端确认（连接被关闭）";
    if (!handshakeCloseDetail.empty()) res.error += L"（" + handshakeCloseDetail + L"）";
    goto cleanup;
   }
   // 若握手帧本身已携带评测结果或 final 标记，需要合并到结果状态；
   // 否则后续会继续发送音频并等待一个可能永远不会再来的最终帧。
   if (hs.hasResult)
   {
    rx.lastResult = hs.lastResult;
    rx.lastResultRaw = std::move(hs.lastResultRaw);
    rx.hasResult = true;
    rx.resultParseError = false;
    rx.error.clear();
   }
   if (hs.finalSeen) rx.finalSeen = true;
   if (hs.resultParseError && !rx.hasResult)
   {
    rx.resultParseError = true;
    if (rx.error.empty()) rx.error = hs.error;
   }
   // 若服务端把握手 JSON 和后续帧合并在同一条消息里，把剩余完整 JSON 转入结果状态，避免丢弃。
   std::string extra;
   while (ExtractJsonObject(handshakeText, extra))
   {
    ProcessSoeMessage(extra, rx);
    if (rx.failed || rx.finalSeen) break;
   }
   // 同帧中若包含第二条尚未收完整的 JSON，不能丢掉；留给后续接收循环继续拼接。
   if (!handshakeText.empty())
   {
    pendingText = std::move(handshakeText);
    handshakeText.clear();
   }
   if (rx.failed)
   {
    res.error = rx.error;
    goto cleanup;
   }
  }

  // 一旦已经拿到评测结果或 final，不要再发送音频；否则会重复提交并等待可能不会到来的最终帧。
  if (!rx.finalSeen && !rx.hasResult)
  {
   // 录音识别模式（rec_mode=1）要求把整段音频作为一个 binary message 一次性发送。
   // 官方 SDK 也是直接发送完整音频；不要拆成多条消息，否则可能触发 4000/4011 错误。
   if (audio.size() > 0xFFFFFFFFull)
   {
    res.error = L"音频数据过大，无法发送";
    goto cleanup;
   }
   // 一旦尝试发送音频，即使 WinHTTP 返回失败也不能证明服务端未收到/未计费；
   // 按保守策略记为可能已计费（与 HTTP 发送阶段失败的处理一致），避免误退本地额度。
   res.mayHaveBeenBilled = true;
   mayHaveBeenBilledOut = true;
   DWORD err = ::WinHttpWebSocketSend(hWebSocket,
                                      WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,
                                      const_cast<uint8_t*>(audio.data()),
                                      static_cast<DWORD>(audio.size()));
   if (err != ERROR_SUCCESS)
   {
    // 连接已异常，清理时不再尝试完整关闭握手。
    webSocketGuard.sendClose = false;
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
    webSocketGuard.sendClose = false;
    res.error = L"发送结束标识失败，错误码 " + std::to_wstring(err);
    goto cleanup;
   }
  }

  {
   std::string textBuf = std::move(pendingText);
   bool connectionClosed = false;
   std::wstring closeDetail;
   std::vector<BYTE> recvBuf(65536);

   for (;;)
   {
    if (rx.finalSeen) break;
    if (::GetTickCount64() >= totalDeadline)
    {
     webSocketGuard.sendClose = false;
     res.error = L"接收评测结果超时（超过设定的总超时时间）";
     goto cleanup;
    }
    DWORD bytesRead = 0;
    WINHTTP_WEB_SOCKET_BUFFER_TYPE bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
    DWORD err = ERROR_SUCCESS;
    for (;;)
    {
     if (!applyRemainingTimeout()) goto cleanup;
     bytesRead = 0;
     bufferType = WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE;
     err = ::WinHttpWebSocketReceive(hWebSocket, recvBuf.data(),
                                     static_cast<DWORD>(recvBuf.size()), &bytesRead, &bufferType);
     if (err == ERROR_INSUFFICIENT_BUFFER && recvBuf.size() < kMaxSoeBufferBytes)
     {
      // 长句子的逐词 JSON 可能超过初始缓冲区，扩容后继续接收，避免误报网络错误。
      const size_t doubledSize = recvBuf.size() * 2;
      const size_t nextSize = doubledSize < kMaxSoeBufferBytes ? doubledSize : kMaxSoeBufferBytes;
      if (nextSize <= recvBuf.size()) break;
      try { recvBuf.resize(nextSize); } catch (...) { err = ERROR_NOT_ENOUGH_MEMORY; break; }
      continue;
     }
     break;
    }
    if (err != ERROR_SUCCESS)
    {
     if (!rx.finalSeen)
     {
      webSocketGuard.sendClose = false;
      res.error = L"接收评测结果失败，错误码 " + std::to_wstring(err);
      goto cleanup;
     }
     break;
    }

    if (bufferType == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE)
    {
     webSocketGuard.sendClose = false;
     connectionClosed = true;
     closeDetail = DescribeWebSocketCloseBuffer(recvBuf.data(), bytesRead);
     break;
    }

    if (bufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
        bufferType == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE)
    {
     textBuf.append(reinterpret_cast<const char*>(recvBuf.data()), bytesRead);
     if (textBuf.size() > kMaxSoeBufferBytes)
     {
      webSocketGuard.sendClose = false;
      res.error = L"评测响应数据过大（未形成完整 JSON），已中止";
      goto cleanup;
     }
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

   if (!rx.finalSeen)
   {
    if (rx.resultParseError && !rx.hasResult && !rx.error.empty()) res.error = rx.error;
    else if (connectionClosed) res.error = L"连接在返回最终评测结果前关闭（未收到 final=1）";
    else res.error = L"未收到 final=1 最终结束标识，评测结果不完整";
    if (!closeDetail.empty()) res.error += L"（" + closeDetail + L"）";
    goto cleanup;
   }

   if (!rx.hasResult)
   {
    res.error = rx.resultParseError && !rx.error.empty()
     ? rx.error : L"未收到评测结果（服务端未返回有效 result）";
    goto cleanup;
   }

   if (!rx.lastResult.is_object() || !HasScoringFields(rx.lastResult))
   {
    res.error = L"评测结果为空或缺少有效评分字段";
    goto cleanup;
   }

   try
   {
    ParseSentenceInfo(rx.lastResult, res);
   }
   catch (...)
   {
    res.error = L"评测结果解析失败（字段格式异常）";
    goto cleanup;
   }
   res.success = true;
   res.rawJson = rx.lastResultRaw;
  }

cleanup:
  // 句柄由 WinHttpHandleGuard 在 return 时按依赖顺序关闭（含异常路径）。
  return res;
 }

 struct SoeIoContext
 {
  std::wstring host;
  std::wstring pathAndQuery;
  std::vector<uint8_t> audio;
  DWORD timeoutMs = 0;
  INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
  std::atomic<bool> billed{ false };
  EvalResult result;
  HANDLE doneEvent = nullptr;
  ~SoeIoContext()
  {
   if (doneEvent) ::CloseHandle(doneEvent);
  }
 };

 unsigned __stdcall SoeIoWorker(void* param)
 {
  std::unique_ptr<std::shared_ptr<SoeIoContext>> holder(
   static_cast<std::shared_ptr<SoeIoContext>*>(param));
  std::shared_ptr<SoeIoContext> ctx = *holder;
  holder.reset();
  try
  {
   ctx->result = SoeWebSocketEvaluateImpl(ctx->host, ctx->pathAndQuery, ctx->audio,
                                          ctx->timeoutMs, ctx->port, ctx->billed);
  }
  catch (const std::exception& e)
  {
   try
   {
    ctx->result = EvalResult{};
    // 异常路径同样要保留“可能已计费”标记：音频一旦发出，即使解析/收尾阶段异常也不能退款。
    ctx->result.mayHaveBeenBilled = ctx->billed.load();
    ctx->result.error = L"评测过程发生异常，请重试。";
    const char* what = e.what();
    if (what && *what) ctx->result.error += L"（" + Utf8ToWide(what) + L"）";
   }
   catch (...) {}
  }
  catch (...)
  {
   try
   {
    ctx->result = EvalResult{};
    ctx->result.mayHaveBeenBilled = ctx->billed.load();
    ctx->result.error = L"评测过程发生未知异常，请重试。";
   }
   catch (...) {}
  }
  if (ctx->doneEvent) ::SetEvent(ctx->doneEvent);
  return 0;
 }

 // 硬超时兜底：WinHttpWebSocketReceive 是阻塞调用，实测不受 WinHttpSetTimeouts 约束，
  // 因此把整段 WebSocket 会话放到工作线程执行，调用线程只按总超时等待完成事件。
  // 超时后放弃等待并立即返回错误，工作线程及其上下文（shared_ptr）在后台自然结束并释放；
  // 调用方可以马上恢复界面/关闭程序，不会再被无响应的服务端永久卡住。
 EvalResult SoeWebSocketEvaluate(const std::wstring& host,
                                 const std::wstring& pathAndQuery,
                                 const std::vector<uint8_t>& audio,
                                 DWORD timeoutMs,
                                 INTERNET_PORT port,
                                 std::atomic<bool>& mayHaveBeenBilledOut)
 {
  EvalResult res;
  mayHaveBeenBilledOut = false;
  const DWORD waitMs = timeoutMs > 0 ? timeoutMs : 60000;
  // 工作线程共享的上下文：正常/超时/异常三条路径都要能从它读回 billed 标记。
  std::shared_ptr<SoeIoContext> ctx;
  // 提到 try 外：拷贝结果（res = ctx->result）抛异常时也要能关闭已创建的线程句柄，避免泄漏。
  HANDLE hThread = nullptr;
  try
  {
   ctx = std::make_shared<SoeIoContext>();
   ctx->host = host;
   ctx->pathAndQuery = pathAndQuery;
   ctx->audio = audio;
   ctx->timeoutMs = waitMs;
   ctx->port = port;
   ctx->doneEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
   if (!ctx->doneEvent)
   {
    res.error = L"创建评测同步事件失败，错误码 " + std::to_wstring(::GetLastError());
    return res;
   }
   std::shared_ptr<SoeIoContext>* holder = nullptr;
   try
   {
    holder = new std::shared_ptr<SoeIoContext>(ctx);
   }
   catch (...)
   {
    res.error = L"评测线程参数分配失败（内存不足）";
    return res;
   }
   hThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, SoeIoWorker, holder, 0, nullptr));
   if (!hThread)
   {
    delete holder;
    res.error = L"创建评测工作线程失败，错误码 " + std::to_wstring(::GetLastError());
    return res;
   }
   const DWORD w = ::WaitForSingleObject(ctx->doneEvent, waitMs);
   if (w == WAIT_OBJECT_0)
   {
    res = ctx->result; // 工作线程在 SetEvent 之前已写完结果；共享所有权保证此处上下文仍存活
    mayHaveBeenBilledOut = ctx->billed.load();
    // 兜底：无论结果从哪条路径产出，只要音频实际发出过（billed=true）就保留“可能已计费”标记。
    if (mayHaveBeenBilledOut.load()) res.mayHaveBeenBilled = true;
    ::WaitForSingleObject(hThread, 1000); // 工作线程随后立即退出；即使超时也不影响已取得的结果
    ::CloseHandle(hThread);
    hThread = nullptr;
    return res;
   }
   // 超时：给工作线程一个极短的收尾窗口，尽量捕获它在“刚要发送音频”时置位的 billed，
   // 然后再读取原子标记；不等待线程本身结束，随后关闭句柄即分离。
   // 工作线程持有 ctx 的 shared_ptr，结束后自行释放；billed 是原子量，读取不会产生数据竞争。
   if (!ctx->billed.load())
    ::WaitForSingleObject(ctx->doneEvent, 100);
   const unsigned long long secs = (static_cast<unsigned long long>(waitMs) + 999ull) / 1000ull;
   res.error = L"评测超时（已超过 " + std::to_wstring(secs) + L" 秒总时长），已停止等待服务端响应";
   const bool billedAtTimeout = ctx->billed.load();
   mayHaveBeenBilledOut = billedAtTimeout;
   res.mayHaveBeenBilled = billedAtTimeout;
   ::CloseHandle(hThread); // 不等待线程结束：关闭句柄即分离，线程结束后系统自动回收
   hThread = nullptr;
   return res;
  }
  catch (...)
  {
   // 构造上下文或等待阶段抛异常（如拷贝结果时内存不足）：若上下文已创建，仍按其 billed 标记决定是否可退款。
   if (hThread)
   {
    ::CloseHandle(hThread);
    hThread = nullptr;
   }
   if (ctx)
   {
    try { mayHaveBeenBilledOut = ctx->billed.load(); } catch (...) {}
   }
   res = EvalResult{};
   res.mayHaveBeenBilled = mayHaveBeenBilledOut.load();
   res.error = L"评测过程发生内存或内部异常，请重试。";
   return res;
  }
 }

// 统计参考文本中的英文词数（按空白分词，忽略纯标点 token），
// 用于自动选择 SOE 句子模式（≤30 词）或段落模式（≤120 词）。
size_t CountEnglishWords(const std::wstring& text)
{
 auto isWordChar = [](wchar_t c) {
  return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
         (c >= L'A' && c <= L'Z') || (c >= 0x4E00 && c <= 0x9FFF);
 };
 size_t count = 0;
 bool inToken = false;
 bool tokenHasWord = false;
 for (wchar_t c : text)
 {
  if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000)
  {
   if (inToken && tokenHasWord) ++count;
   inToken = false;
   tokenHasWord = false;
  }
  else
  {
   inToken = true;
   if (isWordChar(c)) tokenHasWord = true;
  }
 }
 if (inToken && tokenHasWord) ++count;
 return count;
}

// 上传前做一次轻量但完整的 WAV 容器校验：主流程虽已用 ParseWavData 验证过录音，
// 但 EvaluateSpeech 是公共入口，不能把任意字节流当 WAV 发给服务端。
bool IsValidPcmWavForEval(const std::vector<uint8_t>& wav)
{
 if (wav.size() < 44) return false;
 speakcraft::PcmWavInfo info;
 return speakcraft::ParsePcmWav(wav, info);
}

} // namespace

EvalResult EvaluateSpeech(const EvalConfig& cfg,
                          const std::wstring& appIdStr,
                          const std::wstring& refText,
                          const std::vector<uint8_t>& wavData,
                          bool* requestAttempted)
{
 EvalResult res{};
 if (requestAttempted) *requestAttempted = false;

 auto setErrorSafe = [&res](const wchar_t* base, const char* detail) {
  try
  {
   std::wstring msg = base ? base : L"";
   if (detail && *detail) msg += L"（" + Utf8ToWide(detail) + L"）";
   res.error = std::move(msg);
  }
  catch (...)
  {
   try { res.error = base ? base : L""; } catch (...) {}
  }
 };

 unsigned long long appId = 0;
 std::wstring hostW;
 INTERNET_PORT evalPort = INTERNET_DEFAULT_HTTPS_PORT;
 // 界面可分别配置评测超时；这里只做基本下限保护（10 秒），真实等待时间与设置一致。
 DWORD timeout = cfg.timeoutMs > 0 ? static_cast<DWORD>(cfg.timeoutMs) : 60000;
 if (timeout < 10000) timeout = 10000;
 std::string pathAndQuery;
 std::atomic<bool> billed{ false };

 try
 {
  // 校验、AppId 解析、参数构造、签名等全部本地准备都放在 try 内：
  // 此阶段尚未发出任何网络请求，若抛异常必须按“未计费”返回，避免调用方误保留额度。
  // 目前只实现了腾讯智聆新版 WebSocket 协议；不支持的 provider 明确拒绝，避免误调用。
  if (!cfg.provider.empty() && cfg.provider != L"tencent_soen" && cfg.provider != L"tencent")
  {
   res.error = L"暂不支持的评测服务商：" + cfg.provider + L"（当前仅支持 tencent_soen）";
   return res;
  }

  {
   std::string appIdU8 = WideToUtf8(appIdStr);
   // 去除首尾空白，要求整串为纯数字，避免 std::stoull("123abc") 静默接受。
   size_t b = 0, e = appIdU8.size();
   while (b < e && std::isspace(static_cast<unsigned char>(appIdU8[b]))) ++b;
   while (e > b && std::isspace(static_cast<unsigned char>(appIdU8[e - 1]))) --e;
   if (b == e)
   {
    res.error = L"AppId不能为空";
    return res;
   }
   bool allDigits = true;
   for (size_t i = b; i < e; ++i)
   {
    if (!std::isdigit(static_cast<unsigned char>(appIdU8[i]))) { allDigits = false; break; }
   }
   if (!allDigits)
   {
    res.error = L"AppId格式错误，必须是数字";
    return res;
   }
   try
   {
    appId = std::stoull(appIdU8.substr(b, e - b));
   }
   catch (...)
   {
    res.error = L"AppId格式错误，必须是数字";
    return res;
   }
  }

  if (appId == 0)
  {
   res.error = L"AppId格式错误，必须是有效的数字";
   return res;
  }

  if (wavData.size() <= 44)
  {
   res.error = L"wav音频数据为空或太短";
   return res;
  }
  if (!IsValidPcmWavForEval(wavData))
  {
   res.error = L"wav音频数据格式无效（需要 PCM WAV，且包含完整的 fmt/data 块）";
   return res;
  }
  if (cfg.secretId.empty() || cfg.secretKey.empty())
  {
   res.error = L"SecretId/SecretKey未配置";
   return res;
  }

  // 句子模式最多 30 个英文单词；超长句自动切段落模式（最多 120 词）。
  // 超过 120 词在本地直接拦截，避免发出注定返回 4104 的请求。
  int effectiveEvalMode = cfg.evalMode;
  if (cfg.evalMode == 1)
  {
   const size_t wordCount = CountEnglishWords(refText);
   if (wordCount > 120)
   {
    res.error = L"当前句子约 " + std::to_wstring(wordCount) +
     L" 个英文单词，超过腾讯智聆段落模式 120 词上限，请拆分为较短句子后再评测。";
    return res;
   }
   if (wordCount > 30) effectiveEvalMode = 2; // 31~120 词自动使用段落模式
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
  params["eval_mode"] = std::to_string(effectiveEvalMode);
  params["score_coeff"] = FormatScoreCoeff(1.0);
  params["rec_mode"] = "1"; // 录音模式：一次性发送完整音频
  params["sentence_info_enabled"] = "1"; // 同步返回评测中间/最终结果
  if (!refTextU8.empty()) params["ref_text"] = refTextU8;

  bool endpointValid = true;
  hostW = WsHostFromEndpoint(cfg.endpoint, &evalPort, &endpointValid);
  if (!endpointValid)
  {
   res.error = L"评测接口地址格式错误，应填写主机名、主机名:端口或 https://主机名[:端口]（端口 1~65535），且不能包含账号信息或非 https:// 协议。";
   return res;
  }
  std::string host = WideToUtf8(hostW);
  // 默认 443 端口时签名 host 不含端口；自定义非 443 端口按标准 HTTP Host 头带上 :port。
  // IPv6 字面量在 Host 头（以及签名原文）中必须带方括号，避免与 WinHTTP 实际发送的 Host 不一致。
  if (host.find(':') != std::string::npos && (host.empty() || host.front() != '['))
  {
   host = "[" + host + "]";
  }
  if (evalPort != INTERNET_DEFAULT_HTTPS_PORT)
  {
   host += ":" + std::to_string(evalPort);
  }
  const std::string path = "/soe/api";

  // 生成签名时不对参数做 URL 编码；实际请求时才对 key/value 做 URL 编码。
  std::string signSource = BuildSignSource(host, path, appId, params);
  std::wstring signDiag;
  std::string signatureRaw = HmacSha1Base64(WideToUtf8(cfg.secretKey), signSource, &signDiag);
  if (signatureRaw.empty())
  {
   res.error = L"签名计算失败";
   if (!signDiag.empty()) res.error += L"：" + signDiag;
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

  pathAndQuery = path + "/" + std::to_string(appId) + "?" + qs.str();
 }
 catch (const std::exception& e)
 {
  res = EvalResult{};
  res.mayHaveBeenBilled = false;
  if (requestAttempted) *requestAttempted = false;
  setErrorSafe(L"评测准备过程发生异常，请重试。", e.what());
  return res;
 }
 catch (...)
 {
  res = EvalResult{};
  res.mayHaveBeenBilled = false;
  if (requestAttempted) *requestAttempted = false;
  setErrorSafe(L"评测准备过程发生未知异常，请重试。", nullptr);
  return res;
 }

 try
 {
  res = SoeWebSocketEvaluate(hostW, Utf8ToWide(pathAndQuery), wavData, timeout, evalPort, billed);
  if (requestAttempted) *requestAttempted = billed;
 }
 catch (const std::exception& e)
 {
  // 音频发出后若发生内存分配等异常，也必须按“可能已计费”处理，避免误退额度。
  if (requestAttempted) *requestAttempted = billed;
  res = EvalResult{};
  res.mayHaveBeenBilled = billed;
  setErrorSafe(L"评测过程发生异常，请重试。", e.what());
  return res;
 }
 catch (...)
 {
  if (requestAttempted) *requestAttempted = billed;
  res = EvalResult{};
  res.mayHaveBeenBilled = billed;
  setErrorSafe(L"评测过程发生未知异常，请重试。", nullptr);
  return res;
 }
 if (!res.success) return res;

 #ifdef _DEBUG
 // 只输出长度，避免把包含用户口语明细的完整原始 JSON 泄露到调试器日志。
 OutputDebugStringA(("SOE eval success, raw bytes=" + std::to_string(res.rawJson.size()) + "\n").c_str());
#endif
 return res;
}
