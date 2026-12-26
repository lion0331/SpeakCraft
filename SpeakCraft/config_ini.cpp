#include "config_ini.h"

#include <windows.h>
#include <wincrypt.h>

#include <cwchar>

#pragma comment(lib, "crypt32.lib")

namespace {

std::wstring Trim(const std::wstring& s) {
 size_t begin = 0;
 while (begin < s.size() && (s[begin] == L' ' || s[begin] == L'\t' ||
 s[begin] == L'\r' || s[begin] == L'\n')) {
 ++begin;
 }
 size_t end = s.size();
 while (end > begin && (s[end - 1] == L' ' || s[end - 1] == L'\t' ||
 s[end - 1] == L'\r' || s[end - 1] == L'\n')) {
 --end;
 }
 return s.substr(begin, end - begin);
}

// ---- 本地密钥保护：使用 Windows DPAPI 按当前用户加密，INI 中只保存 dpapi: 前缀的十六进制密文 ----
// 兼容旧版明文配置：读取时无前缀按明文处理；下次保存设置会自动迁移为密文。
std::string WideToUtf8Local(const std::wstring& s) {
 if (s.empty()) return {};
 int len = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
 if (len <= 0) return {};
 std::string out(static_cast<size_t>(len), '\0');
 ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
 return out;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
 if (s.empty()) return L"";
 int len = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
 if (len <= 0) return L"";
 std::wstring out(static_cast<size_t>(len), L'\0');
 ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
 return out;
}

std::wstring ProtectSecret(const std::wstring& plain) {
 if (plain.empty()) return L"";
 std::string utf8 = WideToUtf8Local(plain);
 DATA_BLOB inBlob = {};
 inBlob.pbData = reinterpret_cast<BYTE*>(utf8.data());
 inBlob.cbData = static_cast<DWORD>(utf8.size());
 DATA_BLOB outBlob = {};
 if (!::CryptProtectData(&inBlob, L"SpeakCraft", nullptr, nullptr, nullptr,
  CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
  return plain; // 极端环境加密失败时保持旧行为，至少不丢配置
 }
 static const wchar_t kHex[] = L"0123456789abcdef";
 std::wstring out = L"dpapi:";
 out.reserve(6 + static_cast<size_t>(outBlob.cbData) * 2);
 for (DWORD i = 0; i < outBlob.cbData; ++i) {
  out += kHex[(outBlob.pbData[i] >> 4) & 0xF];
  out += kHex[outBlob.pbData[i] & 0xF];
 }
 ::LocalFree(outBlob.pbData);
 return out;
}

std::wstring UnprotectSecret(const std::wstring& stored) {
 if (stored.rfind(L"dpapi:", 0) != 0) return stored; // 兼容旧明文
 const std::wstring hex = stored.substr(6);
 if (hex.empty() || (hex.size() % 2) != 0) return L"";
 auto hexVal = [](wchar_t c) -> int {
  if (c >= L'0' && c <= L'9') return c - L'0';
  if (c >= L'a' && c <= L'f') return c - L'a' + 10;
  if (c >= L'A' && c <= L'F') return c - L'A' + 10;
  return -1;
 };
 std::string bytes;
 bytes.resize(hex.size() / 2);
 for (size_t i = 0; i < bytes.size(); ++i) {
  int hi = hexVal(hex[i * 2]);
  int lo = hexVal(hex[i * 2 + 1]);
  if (hi < 0 || lo < 0) return L"";
  bytes[i] = static_cast<char>((hi << 4) | lo);
 }
 DATA_BLOB inBlob = {};
 inBlob.pbData = reinterpret_cast<BYTE*>(bytes.data());
 inBlob.cbData = static_cast<DWORD>(bytes.size());
 DATA_BLOB outBlob = {};
 if (!::CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, 0, &outBlob)) {
  return L""; // 换了 Windows 用户/机器后无法解密，按未配置处理
 }
 std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
 ::LocalFree(outBlob.pbData);
 return Utf8ToWideLocal(utf8);
}

std::wstring GetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& def) {
 wchar_t buf[4096] = {};
 DWORD n = ::GetPrivateProfileStringW(section, key, def.c_str(), buf, 4096, GetIniPath().c_str());
 if (n == 0) return def;
 return Trim(std::wstring(buf, n));
}

int GetIniInt(const wchar_t* section, const wchar_t* key, int def) {
 return static_cast<int>(::GetPrivateProfileIntW(section, key, def, GetIniPath().c_str()));
}

bool SetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& value) {
 return ::WritePrivateProfileStringW(section, key, Trim(value).c_str(), GetIniPath().c_str()) != FALSE;
}

bool SetIniInt(const wchar_t* section, const wchar_t* key, int value) {
 wchar_t buf[32] = {};
 _snwprintf_s(buf, _TRUNCATE, L"%d", value);
 return ::WritePrivateProfileStringW(section, key, buf, GetIniPath().c_str()) != FALSE;
}

std::wstring TodayString() {
 SYSTEMTIME st = {};
 ::GetLocalTime(&st);
 wchar_t buf[16] = {};
 _snwprintf_s(buf, _TRUNCATE, L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);
 return buf;
}

bool ResetUsageIfNeeded() {
 std::wstring today = TodayString();
 std::wstring stored = GetIniString(L"usage", L"last_date", L"");
 if (stored == today) return true;
 // 三个写入都成功才算完成跨日清零；否则让上层报告写入失败，而不是继续读旧计数。
 // 先清零计数、最后写日期：即使中途失败，下次仍会重新执行清零，不会把旧计数带到新的一天。
 bool ok = SetIniInt(L"usage", L"eval_count", 0);
 ok = SetIniInt(L"usage", L"llm_count", 0) && ok;
 ok = SetIniString(L"usage", L"last_date", today) && ok;
 return ok;
}

int SafeLimit(int limit, int def) {
 return limit > 0 ? limit : def;
}

} // namespace

std::wstring GetExeDir() {
 wchar_t buf[32768] = {};
 DWORD n = ::GetModuleFileNameW(nullptr, buf, 32768);
 std::wstring path(buf, n);
 size_t pos = path.find_last_of(L'\\');
 if (pos != std::wstring::npos) path = path.substr(0, pos);
 return path;
}

std::wstring GetIniPath() {
 return GetExeDir() + L"\\SpeakCraft.ini";
}

void LoadConfig(EvalConfig& eval, LlmConfig& llm, Limits& limits) {
 eval.provider = GetIniString(L"eval", L"provider", L"tencent_soen");
 eval.secretId = UnprotectSecret(GetIniString(L"eval", L"secret_id", L""));
 eval.secretKey = UnprotectSecret(GetIniString(L"eval", L"secret_key", L""));
 eval.endpoint = GetIniString(L"eval", L"endpoint", L"soe.cloud.tencent.com");
 eval.appId = GetIniString(L"eval", L"app_id", L"");
 eval.version = GetIniString(L"eval", L"version", L"2018-07-24");
 eval.region = GetIniString(L"eval", L"region", L"ap-guangzhou");
 eval.timeoutMs = GetIniInt(L"eval", L"timeout_ms", 15000);
 if (eval.timeoutMs < 1000) eval.timeoutMs = 15000;
 if (eval.timeoutMs > 300000) eval.timeoutMs = 300000;

 // 历史版本曾写入 REST API 域名；新版智聆口语评测统一使用 WebSocket 域名。
 if (eval.endpoint == L"soe.tencentcloudapi.com" ||
  eval.endpoint == L"soe.api.qcloud.com") {
  eval.endpoint = L"soe.cloud.tencent.com";
 }
 if (eval.provider == L"tencent") eval.provider = L"tencent_soen";
 if (eval.region.empty()) eval.region = L"ap-guangzhou";

 llm.apiKey = UnprotectSecret(GetIniString(L"llm", L"api_key", L""));
 llm.endpoint = GetIniString(L"llm", L"endpoint",
 L"https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions");
 llm.model = GetIniString(L"llm", L"model", L"qwen-omni-flash");
 llm.modelType = GetIniString(L"llm", L"model_type", L"auto");
 llm.timeoutMs = GetIniInt(L"llm", L"timeout_ms", 30000);
 llm.feedbackEnabled = GetIniInt(L"llm", L"enable_feedback", 1) != 0;
 if (llm.timeoutMs < 1000) llm.timeoutMs = 30000;
 if (llm.timeoutMs > 300000) llm.timeoutMs = 300000;

 limits.dailyEvalLimit = GetIniInt(L"limits", L"daily_eval_limit", 200);
 limits.dailyLlmLimit = GetIniInt(L"limits", L"daily_llm_limit", 50);
 if (limits.dailyEvalLimit <= 0) limits.dailyEvalLimit = 200;
 if (limits.dailyLlmLimit <= 0) limits.dailyLlmLimit = 50;

 ResetUsageIfNeeded();
}

bool SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits) {
 bool ok = true;
 ok = SetIniString(L"eval", L"provider", eval.provider) && ok;
 ok = SetIniString(L"eval", L"secret_id", ProtectSecret(eval.secretId)) && ok;
 ok = SetIniString(L"eval", L"secret_key", ProtectSecret(eval.secretKey)) && ok;
 ok = SetIniString(L"eval", L"endpoint", eval.endpoint) && ok;
 ok = SetIniString(L"eval", L"app_id", eval.appId) && ok;
 ok = SetIniString(L"eval", L"version", eval.version) && ok;
 ok = SetIniString(L"eval", L"region", eval.region) && ok;
 ok = SetIniInt(L"eval", L"timeout_ms", eval.timeoutMs) && ok;

 ok = SetIniString(L"llm", L"api_key", ProtectSecret(llm.apiKey)) && ok;
 ok = SetIniString(L"llm", L"endpoint", llm.endpoint) && ok;
 ok = SetIniString(L"llm", L"model", llm.model) && ok;
 ok = SetIniString(L"llm", L"model_type", llm.modelType) && ok;
 ok = SetIniInt(L"llm", L"timeout_ms", llm.timeoutMs) && ok;
 ok = SetIniInt(L"llm", L"enable_feedback", llm.feedbackEnabled ? 1 : 0) && ok;

 ok = SetIniInt(L"limits", L"daily_eval_limit", limits.dailyEvalLimit) && ok;
 ok = SetIniInt(L"limits", L"daily_llm_limit", limits.dailyLlmLimit) && ok;
 return ok;
}

QuotaStatus TryConsumeEval(int dailyLimit) {
 if (!ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 200);
 int used = GetIniInt(L"usage", L"eval_count", 0);
 if (used >= limit) return QuotaStatus::LimitReached;
 if (!SetIniInt(L"usage", L"eval_count", used + 1)) return QuotaStatus::WriteFailed;
 return QuotaStatus::Ok;
}

QuotaStatus TryConsumeLlm(int dailyLimit) {
 if (!ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 50);
 int used = GetIniInt(L"usage", L"llm_count", 0);
 if (used >= limit) return QuotaStatus::LimitReached;
 if (!SetIniInt(L"usage", L"llm_count", used + 1)) return QuotaStatus::WriteFailed;
 return QuotaStatus::Ok;
}

void RefundEval() {
 if (!ResetUsageIfNeeded()) return;
 int used = GetIniInt(L"usage", L"eval_count", 0);
 if (used > 0) SetIniInt(L"usage", L"eval_count", used - 1);
}

void RefundLlm() {
 if (!ResetUsageIfNeeded()) return;
 int used = GetIniInt(L"usage", L"llm_count", 0);
 if (used > 0) SetIniInt(L"usage", L"llm_count", used - 1);
}

int GetEvalUsedToday() {
 ResetUsageIfNeeded();
 return GetIniInt(L"usage", L"eval_count", 0);
}

int GetLlmUsedToday() {
 ResetUsageIfNeeded();
 return GetIniInt(L"usage", L"llm_count", 0);
}

std::wstring GetUsageText(const Limits& limits) {
 wchar_t buf[160] = {};
 _snwprintf_s(buf, _TRUNCATE, L"评测 %d/%d · 大模型 %d/%d",
 GetEvalUsedToday(), limits.dailyEvalLimit,
 GetLlmUsedToday(), limits.dailyLlmLimit);
 return buf;
}