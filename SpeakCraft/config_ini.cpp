#include "config_ini.h"

#include <windows.h>
#include <wincrypt.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cwchar>
#include <utility>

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
constexpr DWORD kConfigInitialChars = 256;
constexpr DWORD kMaxConfigChars = 1024u * 1024u;

bool g_decryptFailedSecretId = false;
bool g_decryptFailedSecretKey = false;
bool g_decryptFailedLlmKey = false;
bool g_usageResetFailed = false;

// 跨进程/多实例额度计数锁：避免两个 SpeakCraft 实例同时读改写 INI 导致突破每日上限。
class ScopedQuotaLock {
public:
 ScopedQuotaLock() {
  m_mutex = ::CreateMutexW(nullptr, FALSE, L"Local\\SpeakCraftQuotaMutex");
  if (m_mutex) {
   const DWORD wait = ::WaitForSingleObject(m_mutex, 5000);
   m_locked = (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED);
  }
 }
 ~ScopedQuotaLock() {
  if (m_mutex) {
   if (m_locked) ::ReleaseMutex(m_mutex);
   ::CloseHandle(m_mutex);
  }
 }
 bool Locked() const { return m_mutex != nullptr && m_locked; }
private:
 HANDLE m_mutex = nullptr;
 bool m_locked = false;
};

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

bool ProtectSecret(const std::wstring& plain, std::wstring& protectedOut) {
 protectedOut.clear();
 if (plain.empty()) return true; // 空值允许保存为空，表示清除密钥
 std::string utf8 = WideToUtf8Local(plain);
 DATA_BLOB inBlob = {};
 inBlob.pbData = reinterpret_cast<BYTE*>(utf8.data());
 inBlob.cbData = static_cast<DWORD>(utf8.size());
 DATA_BLOB outBlob = {};
 if (!::CryptProtectData(&inBlob, L"SpeakCraft", nullptr, nullptr, nullptr,
  CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
  return false; // 加密失败时绝不静默写明文
 }
 struct LocalFreeGuard
 {
  void* ptr = nullptr;
  ~LocalFreeGuard() { if (ptr) ::LocalFree(ptr); }
 } outGuard{ outBlob.pbData };
 static const wchar_t kHex[] = L"0123456789abcdef";
 std::wstring out = L"dpapi:";
 out.reserve(6 + static_cast<size_t>(outBlob.cbData) * 2);
 for (DWORD i = 0; i < outBlob.cbData; ++i) {
  out += kHex[(outBlob.pbData[i] >> 4) & 0xF];
  out += kHex[outBlob.pbData[i] & 0xF];
 }
 protectedOut = std::move(out);
 return true;
}

std::wstring UnprotectSecret(const std::wstring& stored, bool& decryptFailed) {
 decryptFailed = false;
 if (stored.rfind(L"dpapi:", 0) != 0) return stored; // 兼容旧明文
 const std::wstring hex = stored.substr(6);
 if (hex.empty() || (hex.size() % 2) != 0) { decryptFailed = true; return L""; }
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
  if (hi < 0 || lo < 0) { decryptFailed = true; return L""; }
  bytes[i] = static_cast<char>((hi << 4) | lo);
 }
 DATA_BLOB inBlob = {};
 inBlob.pbData = reinterpret_cast<BYTE*>(bytes.data());
 inBlob.cbData = static_cast<DWORD>(bytes.size());
 DATA_BLOB outBlob = {};
 if (!::CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
  decryptFailed = true;
  return L""; // 换了 Windows 用户/机器后无法解密，按未配置处理，但由上层提示且不覆盖原密文
 }
 struct LocalFreeGuard
 {
  void* ptr = nullptr;
  ~LocalFreeGuard() { if (ptr) ::LocalFree(ptr); }
 } outGuard{ outBlob.pbData };
 std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
 return Utf8ToWideLocal(utf8);
}

std::wstring GetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& def) {
 // 动态扩容，避免长 DPAPI 密文或路径被固定 16K 缓冲区静默截断。
 DWORD size = kConfigInitialChars;
 for (;;) {
  std::wstring buf(size, L'\0');
  const DWORD n = ::GetPrivateProfileStringW(section, key, def.c_str(), buf.data(), size, GetIniPath().c_str());
  if (n == 0) return def;
  // GetPrivateProfileStringW 在缓冲区不够时可能返回 size-1；等于 size-1 时不能当作完整值，
  // 必须扩容重试，否则长 DPAPI 密文/路径会被静默截断。
  if (n < size - 1) {
   buf.resize(n);
   return Trim(buf);
  }
  if (size >= kMaxConfigChars) {
   buf.resize(size - 1);
   return Trim(buf);
  }
  size = (std::min)(size * 2, kMaxConfigChars);
 }
}

enum class IniIntState {
 Missing,
 Invalid,
 Value
};

// 区分“键不存在”和“键存在但内容损坏”，配额路径必须把两者分开处理。
IniIntState ReadIniIntValue(const wchar_t* section, const wchar_t* key, int& out) {
 // 用带控制字符的哨兵默认值区分“键不存在”和“键存在但为空值”。
 static const wchar_t kMissing[] = L"\x1F__SPEAKCRAFT_INI_MISSING__";
 wchar_t buf[128] = {};
 const DWORD n = ::GetPrivateProfileStringW(section, key, kMissing, buf, 128, GetIniPath().c_str());
 if (n == 0) return IniIntState::Invalid; // 键存在但为空，或 API 读取失败
 if (n == static_cast<DWORD>(std::wcslen(kMissing)) && std::wcscmp(buf, kMissing) == 0) {
  return IniIntState::Missing;
 }
 if (n >= 127) {
  std::wstring tooLong(buf, 127);
  tooLong = Trim(tooLong);
  if (tooLong.empty()) return IniIntState::Invalid;
  out = (!tooLong.empty() && tooLong.front() == L'-') ? INT_MIN : INT_MAX;
  return IniIntState::Value;
 }
 std::wstring text = Trim(std::wstring(buf, n));
 if (text.empty()) return IniIntState::Invalid;
 errno = 0;
 wchar_t* end = nullptr;
 const long long v = std::wcstoll(text.c_str(), &end, 10);
 if (!end || end == text.c_str() || *end != L'\0') return IniIntState::Invalid;
 if (errno == ERANGE) {
  out = (!text.empty() && text.front() == L'-') ? INT_MIN : INT_MAX;
  return IniIntState::Value;
 }
 if (v > INT_MAX) out = INT_MAX;
 else if (v < INT_MIN) out = INT_MIN;
 else out = static_cast<int>(v);
 return IniIntState::Value;
}

int GetIniInt(const wchar_t* section, const wchar_t* key, int def) {
 // 不能直接把 GetPrivateProfileIntW 的 UINT 强转成 int：超大计数会变负，
 // 随后配额统计会把它当成 0 而绕过当日上限。这里按十进制解析并做饱和/范围检查。
 int value = 0;
 if (ReadIniIntValue(section, key, value) == IniIntState::Value) return value;
 return def;
}

bool ReadQuotaCount(const wchar_t* key, int& out) {
 int value = 0;
 if (ReadIniIntValue(L"usage", key, value) != IniIntState::Value) return false;
 if (value < 0) return false;
 out = value;
 return true;
}

void FlushIniCache(const std::wstring& path) {
 // best-effort 刷新 profile 缓存，减少多实例之间读取到旧配额计数的窗口。
 ::WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
}

bool SetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& value) {
 const std::wstring path = GetIniPath();
 if (::WritePrivateProfileStringW(section, key, Trim(value).c_str(), path.c_str()) == FALSE) return false;
 FlushIniCache(path);
 return true;
}

bool SetIniInt(const wchar_t* section, const wchar_t* key, int value) {
 wchar_t buf[32] = {};
 _snwprintf_s(buf, _TRUNCATE, L"%d", value);
 const std::wstring path = GetIniPath();
 if (::WritePrivateProfileStringW(section, key, buf, path.c_str()) == FALSE) return false;
 FlushIniCache(path);
 return true;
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
 // 先清零计数、最后写日期：只有两个计数都清零成功才写日期，
 // 避免中途失败却把日期写成今天，导致旧计数被当成今天的计数沿用一整天。
 bool ok = SetIniInt(L"usage", L"eval_count", 0);
 ok = SetIniInt(L"usage", L"llm_count", 0) && ok;
 if (ok) ok = SetIniString(L"usage", L"last_date", today);
 return ok;
}

int SafeLimit(int limit, int def) {
 return limit > 0 ? limit : def;
}

} // namespace

std::wstring GetExeDir() {
 // 动态扩容直到获取完整路径；固定 32768 缓冲区在极端长路径下可能被截断而找不到 INI。
 DWORD size = MAX_PATH;
 std::wstring path;
 for (;;) {
  path.resize(size);
  const DWORD n = ::GetModuleFileNameW(nullptr, path.data(), size);
  if (n == 0) return L"";
  if (n < size) {
   path.resize(n);
   break;
  }
  if (size >= 32768) {
   path.resize(n);
   break;
  }
  size = (std::min)(size * 2, static_cast<DWORD>(32768));
 }
 size_t pos = path.find_last_of(L'\\');
 if (pos != std::wstring::npos) path = path.substr(0, pos);
 return path;
}

std::wstring GetIniPath() {
 return GetExeDir() + L"\\SpeakCraft.ini";
}

void LoadConfig(EvalConfig& eval, LlmConfig& llm, Limits& limits) {
 // 与 SaveConfig/TryConsume* 共用同一把跨进程锁，避免多实例并发时读到半写入的新旧混合配置
 // （例如新 SecretId 搭配旧 SecretKey），也保证额度日期清零读取一致。
 ScopedQuotaLock lock;
 const bool locked = lock.Locked();

 eval.provider = GetIniString(L"eval", L"provider", L"tencent_soen");
 g_decryptFailedSecretId = false;
 g_decryptFailedSecretKey = false;
 g_decryptFailedLlmKey = false;
 eval.secretId = UnprotectSecret(GetIniString(L"eval", L"secret_id", L""), g_decryptFailedSecretId);
 eval.secretKey = UnprotectSecret(GetIniString(L"eval", L"secret_key", L""), g_decryptFailedSecretKey);
 eval.endpoint = GetIniString(L"eval", L"endpoint", L"soe.cloud.tencent.com");
 eval.appId = GetIniString(L"eval", L"app_id", L"");
 eval.version = GetIniString(L"eval", L"version", L"2018-07-24");
 eval.region = GetIniString(L"eval", L"region", L"ap-guangzhou");
 eval.timeoutMs = GetIniInt(L"eval", L"timeout_ms", 60000);
 // 评测至少保留 30 秒接收窗口；旧版单字段默认 15 秒会迁移到 60 秒，避免 15 秒录音评测被过早中断。
 if (eval.timeoutMs < 30000) eval.timeoutMs = 60000;
 if (eval.timeoutMs > 300000) eval.timeoutMs = 300000;

 // 历史版本曾写入 REST API 域名；新版智聆口语评测统一使用 WebSocket 域名。
 if (eval.endpoint == L"soe.tencentcloudapi.com" ||
  eval.endpoint == L"soe.api.qcloud.com") {
  eval.endpoint = L"soe.cloud.tencent.com";
 }
 if (eval.provider == L"tencent") eval.provider = L"tencent_soen";
 if (eval.region.empty()) eval.region = L"ap-guangzhou";

 llm.apiKey = UnprotectSecret(GetIniString(L"llm", L"api_key", L""), g_decryptFailedLlmKey);
 llm.endpoint = GetIniString(L"llm", L"endpoint",
 L"https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions");
 llm.model = GetIniString(L"llm", L"model", L"qwen-omni-flash");
 llm.modelType = GetIniString(L"llm", L"model_type", L"auto");
 llm.timeoutMs = GetIniInt(L"llm", L"timeout_ms", 120000);
 // 多模态音频生成耗时较长，低于 60 秒容易在生成阶段误触发接收超时；旧配置里与评测共用的 15/30 秒会迁移到 60 秒。
 if (llm.timeoutMs < 60000) llm.timeoutMs = 60000;
 if (llm.timeoutMs > 300000) llm.timeoutMs = 300000;
 llm.feedbackEnabled = GetIniInt(L"llm", L"enable_feedback", 1) != 0;

 limits.dailyEvalLimit = GetIniInt(L"limits", L"daily_eval_limit", 200);
 limits.dailyLlmLimit = GetIniInt(L"limits", L"daily_llm_limit", 50);
 if (limits.dailyEvalLimit <= 0) limits.dailyEvalLimit = 200;
 if (limits.dailyLlmLimit <= 0) limits.dailyLlmLimit = 50;

 g_usageResetFailed = !locked || !ResetUsageIfNeeded();
}

bool SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits) {
 // 第一步：先把所有需要加密的密钥完成加密，再进行任何 INI 写入。
 // 这样 DPAPI 加密失败时不会出现前面字段已写入、后面密钥没保存的半成品配置。
 const bool skipSecretId = g_decryptFailedSecretId && eval.secretId.empty();
 const bool skipSecretKey = g_decryptFailedSecretKey && eval.secretKey.empty();
 const bool skipLlmKey = g_decryptFailedLlmKey && llm.apiKey.empty();
 std::wstring storedSecretId;
 std::wstring storedSecretKey;
 std::wstring storedLlmKey;
 if (!skipSecretId && !ProtectSecret(eval.secretId, storedSecretId)) return false;
 if (!skipSecretKey && !ProtectSecret(eval.secretKey, storedSecretKey)) return false;
 if (!skipLlmKey && !ProtectSecret(llm.apiKey, storedLlmKey)) return false;

 // 与额度计数共用同一把跨进程锁，避免设置保存与另一实例的 TryConsume*/Refund* 读写 INI 相互覆盖。
 ScopedQuotaLock lock;
 if (!lock.Locked()) return false;

 bool ok = true;
 auto apply = [&ok](bool result) -> bool {
  if (!result) ok = false;
  return result;
 };
 auto writeSecret = [&apply, &ok](const wchar_t* section, const wchar_t* key,
  const std::wstring& stored, bool skip, bool& decryptFailedFlag) {
  if (skip) return; // 解密失败且用户留空：保留旧密文，本次不算写失败
  if (apply(SetIniString(section, key, stored))) decryptFailedFlag = false;
 };

 apply(SetIniString(L"eval", L"provider", eval.provider));
 writeSecret(L"eval", L"secret_id", storedSecretId, skipSecretId, g_decryptFailedSecretId);
 writeSecret(L"eval", L"secret_key", storedSecretKey, skipSecretKey, g_decryptFailedSecretKey);
 apply(SetIniString(L"eval", L"endpoint", eval.endpoint));
 apply(SetIniString(L"eval", L"app_id", eval.appId));
 apply(SetIniString(L"eval", L"version", eval.version));
 apply(SetIniString(L"eval", L"region", eval.region));
 apply(SetIniInt(L"eval", L"timeout_ms", eval.timeoutMs));

 writeSecret(L"llm", L"api_key", storedLlmKey, skipLlmKey, g_decryptFailedLlmKey);
 apply(SetIniString(L"llm", L"endpoint", llm.endpoint));
 apply(SetIniString(L"llm", L"model", llm.model));
 apply(SetIniString(L"llm", L"model_type", llm.modelType));
 apply(SetIniInt(L"llm", L"timeout_ms", llm.timeoutMs));
 apply(SetIniInt(L"llm", L"enable_feedback", llm.feedbackEnabled ? 1 : 0));

 apply(SetIniInt(L"limits", L"daily_eval_limit", limits.dailyEvalLimit));
 apply(SetIniInt(L"limits", L"daily_llm_limit", limits.dailyLlmLimit));
 return ok;
}

QuotaStatus TryConsumeEval(int dailyLimit) {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 200);
 int used = 0;
 // 损坏/空/缺失的计数绝不能回退成 0，否则一次半写入就会重置当日额度。
 if (!ReadQuotaCount(L"eval_count", used)) return QuotaStatus::WriteFailed;
 if (used >= limit) return QuotaStatus::LimitReached;
 if (used >= 0x7FFFFFFF) return QuotaStatus::WriteFailed;
 if (!SetIniInt(L"usage", L"eval_count", used + 1)) return QuotaStatus::WriteFailed;
 return QuotaStatus::Ok;
}

QuotaStatus TryConsumeLlm(int dailyLimit) {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 50);
 int used = 0;
 if (!ReadQuotaCount(L"llm_count", used)) return QuotaStatus::WriteFailed;
 if (used >= limit) return QuotaStatus::LimitReached;
 if (used >= 0x7FFFFFFF) return QuotaStatus::WriteFailed;
 if (!SetIniInt(L"usage", L"llm_count", used + 1)) return QuotaStatus::WriteFailed;
 return QuotaStatus::Ok;
}

void RefundEval() {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return;
 int used = 0;
 if (!ReadQuotaCount(L"eval_count", used)) return;
 if (used > 0) SetIniInt(L"usage", L"eval_count", used - 1);
}

void RefundLlm() {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return;
 int used = 0;
 if (!ReadQuotaCount(L"llm_count", used)) return;
 if (used > 0) SetIniInt(L"usage", L"llm_count", used - 1);
}

int GetEvalUsedToday() {
 ScopedQuotaLock lock;
 if (lock.Locked()) ResetUsageIfNeeded();
 int used = 0;
 return ReadQuotaCount(L"eval_count", used) ? used : 0;
}

int GetLlmUsedToday() {
 ScopedQuotaLock lock;
 if (lock.Locked()) ResetUsageIfNeeded();
 int used = 0;
 return ReadQuotaCount(L"llm_count", used) ? used : 0;
}

bool ConfigHasDecryptFailure() {
 return g_decryptFailedSecretId || g_decryptFailedSecretKey || g_decryptFailedLlmKey;
}

bool ConfigUsageResetFailed() {
 return g_usageResetFailed;
}

std::wstring GetUsageText(const Limits& limits) {
 // 同一把跨进程配额锁内一次读出两项计数，避免两次加锁之间另一实例/后台线程修改导致快照不一致。
 int evalUsed = 0;
 int llmUsed = 0;
 {
  ScopedQuotaLock lock;
  if (lock.Locked()) ResetUsageIfNeeded();
  if (!ReadQuotaCount(L"eval_count", evalUsed)) evalUsed = 0;
  if (!ReadQuotaCount(L"llm_count", llmUsed)) llmUsed = 0;
 }
 wchar_t buf[160] = {};
 _snwprintf_s(buf, _TRUNCATE, L"评测 %d/%d · 大模型 %d/%d",
  evalUsed, limits.dailyEvalLimit, llmUsed, limits.dailyLlmLimit);
 return buf;
}