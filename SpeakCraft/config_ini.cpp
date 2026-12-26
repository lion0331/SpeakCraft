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
bool g_readonlyRestoreFailed = false;

// 跨进程/多实例额度计数锁：避免两个 SpeakCraft 实例同时读改写 INI 导致突破每日上限。
class ScopedQuotaLock {
public:
 ScopedQuotaLock(DWORD timeoutMs = 2000) {
  // 优先使用全局命名空间，让不同登录会话（如多用户 RDP 会话）共享同一份 INI 时也能互斥；
  // 无权限创建全局对象时回退到当前会话的 Local 锁，至少保证同会话多实例安全。
  m_mutex = ::CreateMutexW(nullptr, FALSE, L"Global\\SpeakCraftQuotaMutex");
  if (!m_mutex) {
   m_mutex = ::CreateMutexW(nullptr, FALSE, L"Local\\SpeakCraftQuotaMutex");
  }
  if (m_mutex) {
   const DWORD wait = ::WaitForSingleObject(m_mutex, timeoutMs);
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
 if (s.size() > static_cast<size_t>(INT_MAX)) return {};
 int len = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
 if (len <= 0) return {};
 std::string out(static_cast<size_t>(len), '\0');
 ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
 return out;
}

std::wstring Utf8ToWideLocal(const std::string& s) {
 if (s.empty()) return L"";
 if (s.size() > static_cast<size_t>(INT_MAX)) return L"";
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
 if (utf8.empty() || utf8.size() > 0xFFFFFFFFull) return false; // 非空口令转换失败/过大时不能静默写成空密文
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
 if (outBlob.cbData == 0 || outBlob.pbData == nullptr) return L"";
 std::string utf8(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
 return Utf8ToWideLocal(utf8);
}

bool ExistingIniFileIsReadable(const std::wstring& path) {
 const DWORD attrs = ::GetFileAttributesW(path.c_str());
 if (attrs == INVALID_FILE_ATTRIBUTES) return false;
 if (attrs & FILE_ATTRIBUTE_DIRECTORY) return false;
 HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ,
  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
 if (h == INVALID_HANDLE_VALUE) return false;
 ::CloseHandle(h);
 return true;
}

std::wstring GetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& def) {
 // 动态扩容，避免长 DPAPI 密文或路径被固定 16K 缓冲区静默截断。
 // 用哨兵默认值区分“键不存在”和“键存在但值为空”：后者返回空串，而不是被误当成缺失回落到默认值。
 static const wchar_t kMissing[] = L"\x1F__SPEAKCRAFT_INI_MISSING__";
 const std::wstring iniPath = GetIniPath();
 if (iniPath.empty()) return def; // exe 目录不可用时避免回落到盘符根目录
 DWORD size = (std::max)(kConfigInitialChars, static_cast<DWORD>(std::wcslen(kMissing) + 2));
 for (;;) {
  std::wstring buf(size, L'\0');
  const DWORD n = ::GetPrivateProfileStringW(section, key, kMissing, buf.data(), size, iniPath.c_str());
  if (n == 0) {
   // 返回 0 既可能是“键存在且值为空”，也可能是 INI 无法读取（权限/IO/不是有效配置）。
   // 配置文件不存在或可读时按空值处理；存在但打不开时回退默认值，避免把读取失败当成用户清空了配置。
   const DWORD attrs = ::GetFileAttributesW(iniPath.c_str());
   if (attrs == INVALID_FILE_ATTRIBUTES) return def;
   if (!ExistingIniFileIsReadable(iniPath)) return def;
   return L"";
  }
  if (n < size - 1) {
   if (n == static_cast<DWORD>(std::wcslen(kMissing)) && std::wcscmp(buf.c_str(), kMissing) == 0) {
    return def; // 键不存在
   }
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
 const std::wstring iniPath = GetIniPath();
 if (iniPath.empty()) return IniIntState::Missing;
 DWORD size = 128;
 std::wstring text;
 for (;;) {
  std::wstring buf(size, L'\0');
  const DWORD n = ::GetPrivateProfileStringW(section, key, kMissing, buf.data(), size, iniPath.c_str());
  if (n == 0) return IniIntState::Invalid; // 键存在但为空，或 API 读取失败
  if (n < size - 1) {
   if (n == static_cast<DWORD>(std::wcslen(kMissing)) && std::wcscmp(buf.c_str(), kMissing) == 0) {
    return IniIntState::Missing;
   }
   buf.resize(n);
   text = Trim(buf);
   break;
  }
  if (size >= kMaxConfigChars) {
   // 超长数字/内容不再按首字符猜正负饱和，直接判定为损坏值。
   return IniIntState::Invalid;
  }
  size = (std::min)(size * 2, kMaxConfigChars);
 }
 if (text.empty()) return IniIntState::Invalid;
 errno = 0;
 wchar_t* end = nullptr;
 const long long v = std::wcstoll(text.c_str(), &end, 10);
 if (!end || end == text.c_str() || *end != L'\0') return IniIntState::Invalid;
 if (errno == ERANGE || v > INT_MAX || v < INT_MIN) return IniIntState::Invalid;
 out = static_cast<int>(v);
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

bool FlushIniCache(const std::wstring& path) {
 if (path.empty()) return false;
 // 刷新 profile 缓存，减少多实例之间读取到旧配额计数的窗口。
 // 注意：对显式文件路径调用 WritePrivateProfileString(NULL,NULL,NULL,path) 常返回 FALSE/ERROR_FILE_NOT_FOUND
 // （Profile API 认为该路径没有缓存），因此不能只凭该返回值判失败；
 // 这里再实际打开文件并调用 FlushFileBuffers，确认写入真的已经落盘。
 ::WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
 const DWORD attrs = ::GetFileAttributesW(path.c_str());
 if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
 HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
 if (h == INVALID_HANDLE_VALUE) return false;
 const BOOL flushed = ::FlushFileBuffers(h);
 ::CloseHandle(h);
 return flushed != FALSE;
}

bool SetIniStringToPath(const std::wstring& path, const wchar_t* section, const wchar_t* key,
 const std::wstring& value, bool flush) {
 if (path.empty()) return false;
 if (::WritePrivateProfileStringW(section, key, Trim(value).c_str(), path.c_str()) == FALSE) return false;
 if (flush && !FlushIniCache(path)) return false;
 return true;
}

bool SetIniIntToPath(const std::wstring& path, const wchar_t* section, const wchar_t* key,
 int value, bool flush) {
 if (path.empty()) return false;
 wchar_t buf[32] = {};
 _snwprintf_s(buf, _TRUNCATE, L"%d", value);
 if (::WritePrivateProfileStringW(section, key, buf, path.c_str()) == FALSE) return false;
 if (flush && !FlushIniCache(path)) return false;
 return true;
}

bool SetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& value) {
 return SetIniStringToPath(GetIniPath(), section, key, value, true);
}

bool SetIniInt(const wchar_t* section, const wchar_t* key, int value) {
 return SetIniIntToPath(GetIniPath(), section, key, value, true);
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
 const std::wstring dir = GetExeDir();
 if (dir.empty()) return L"";
 return dir + L"\\SpeakCraft.ini";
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
 eval.serverEngineType = GetIniInt(L"eval", L"server_engine_type", 2);
 if (eval.serverEngineType != 1 && eval.serverEngineType != 2) eval.serverEngineType = 2;
 eval.evalMode = GetIniInt(L"eval", L"eval_mode", 1);
 if (eval.evalMode != 1) eval.evalMode = 1;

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
 // 与设置界面上限保持一致，避免手工写入超大值后保存时被界面规则改回。
 if (limits.dailyEvalLimit > 10000) limits.dailyEvalLimit = 10000;
 if (limits.dailyLlmLimit > 10000) limits.dailyLlmLimit = 10000;

 g_usageResetFailed = !locked || !ResetUsageIfNeeded();
 g_readonlyRestoreFailed = false;
}

bool SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits) {
 // 每次保存都重新记录本次的只读属性恢复结果，避免沿用上一次保存的旧标志。
 g_readonlyRestoreFailed = false;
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

 // 先在同目录临时副本上逐项写入，全部成功后再原子替换正式 INI，避免中途失败留下新旧混合配置。
 // 临时文件名每次唯一，避免 Profile API 按路径缓存了上一次已替换/删除的临时文件而写入失败。
 const std::wstring iniPath = GetIniPath();
 if (iniPath.empty()) return false;
 static LONG s_tempSeq = 0;
 const LONG seq = ::InterlockedIncrement(&s_tempSeq);
 const std::wstring tempPath = iniPath + L".tmp." +
  std::to_wstring(::GetCurrentProcessId()) + L"." +
  std::to_wstring(::GetTickCount64()) + L"." + std::to_wstring(seq);
 FlushIniCache(iniPath);
 const DWORD attrs = ::GetFileAttributesW(iniPath.c_str());
 const bool existed = attrs != INVALID_FILE_ATTRIBUTES;
 if (existed) {
  ::DeleteFileW(tempPath.c_str());
  if (!::CopyFileW(iniPath.c_str(), tempPath.c_str(), FALSE)) {
   ::DeleteFileW(tempPath.c_str()); // CopyFile 失败也可能留下部分临时文件
   return false;
  }
  // CopyFileW 会把正式 INI 的只读属性一起复制到临时副本，导致后续 Profile API 写入失败。
  // 临时副本只用于本次原子替换，统一清掉只读/隐藏等属性。
  if (!::SetFileAttributesW(tempPath.c_str(), FILE_ATTRIBUTE_NORMAL)) {
   ::DeleteFileW(tempPath.c_str());
   return false;
  }
 } else {
  ::DeleteFileW(tempPath.c_str());
 }

 auto writeAllTo = [&](const std::wstring& targetPath, bool flush,
  bool& clearSecretId, bool& clearSecretKey, bool& clearLlmKey) -> bool {
  clearSecretId = false;
  clearSecretKey = false;
  clearLlmKey = false;
  auto writeString = [&targetPath, flush](const wchar_t* section, const wchar_t* key, const std::wstring& value) {
   return SetIniStringToPath(targetPath, section, key, value, flush);
  };
  auto writeInt = [&targetPath, flush](const wchar_t* section, const wchar_t* key, int value) {
   return SetIniIntToPath(targetPath, section, key, value, flush);
  };
  auto writeSecret = [&writeString](const wchar_t* section, const wchar_t* key,
   const std::wstring& stored, bool skip, bool& clearFlag) -> bool {
   if (skip) return true; // 解密失败且用户留空：保留旧密文，本次不算写失败
   if (!writeString(section, key, stored)) return false;
   clearFlag = true;
   return true;
  };

  // 遇到首个失败立即停止，不再继续写后续字段。
  if (!writeString(L"eval", L"provider", eval.provider)) return false;
  if (!writeSecret(L"eval", L"secret_id", storedSecretId, skipSecretId, clearSecretId)) return false;
  if (!writeSecret(L"eval", L"secret_key", storedSecretKey, skipSecretKey, clearSecretKey)) return false;
  if (!writeString(L"eval", L"endpoint", eval.endpoint)) return false;
  if (!writeString(L"eval", L"app_id", eval.appId)) return false;
  if (!writeString(L"eval", L"version", eval.version)) return false;
  if (!writeString(L"eval", L"region", eval.region)) return false;
  if (!writeInt(L"eval", L"timeout_ms", eval.timeoutMs)) return false;
  if (!writeInt(L"eval", L"server_engine_type", eval.serverEngineType)) return false;
  if (!writeInt(L"eval", L"eval_mode", eval.evalMode)) return false;

  if (!writeSecret(L"llm", L"api_key", storedLlmKey, skipLlmKey, clearLlmKey)) return false;
  if (!writeString(L"llm", L"endpoint", llm.endpoint)) return false;
  if (!writeString(L"llm", L"model", llm.model)) return false;
  if (!writeString(L"llm", L"model_type", llm.modelType)) return false;
  if (!writeInt(L"llm", L"timeout_ms", llm.timeoutMs)) return false;
  if (!writeInt(L"llm", L"enable_feedback", llm.feedbackEnabled ? 1 : 0)) return false;

  if (!writeInt(L"limits", L"daily_eval_limit", limits.dailyEvalLimit)) return false;
  if (!writeInt(L"limits", L"daily_llm_limit", limits.dailyLlmLimit)) return false;
  return true;
 };

 bool clearSecretId = false;
 bool clearSecretKey = false;
 bool clearLlmKey = false;
 const bool tempWritten = writeAllTo(tempPath, false, clearSecretId, clearSecretKey, clearLlmKey);
 if (!tempWritten) {
  ::DeleteFileW(tempPath.c_str());
  return false; // 临时副本写入失败不能回退到直接改正式 INI，否则原子保存保证失效
 }
 // 替换前先确认临时副本的 profile 缓存已成功刷盘，避免把尚未落盘的文件移过去。
 if (!FlushIniCache(tempPath)) {
  ::DeleteFileW(tempPath.c_str());
  return false;
 }
 auto replaceTarget = [&]() -> bool {
  return ::MoveFileExW(tempPath.c_str(), iniPath.c_str(),
   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
 };
 bool moved = false;
 bool clearedReadonlyForReplace = false;
 for (int attempt = 1; attempt <= 3 && !moved; ++attempt) {
  moved = replaceTarget();
  if (!moved && attempt < 3) ::Sleep(50u * static_cast<DWORD>(attempt));
 }
 // 正式 INI 被用户手工设为只读时原子替换会失败。用户明确点击保存，临时清除只读后重试一次；
 // 若重试仍失败则恢复只读属性，避免失败保存悄悄改动正式文件属性。
 if (!moved) {
  const DWORD targetAttrs = ::GetFileAttributesW(iniPath.c_str());
  if (targetAttrs != INVALID_FILE_ATTRIBUTES &&
   (targetAttrs & FILE_ATTRIBUTE_READONLY) != 0) {
   if (::SetFileAttributesW(iniPath.c_str(), targetAttrs & ~FILE_ATTRIBUTE_READONLY)) {
    clearedReadonlyForReplace = true;
    moved = replaceTarget();
    if (!moved && !::SetFileAttributesW(iniPath.c_str(), targetAttrs)) {
     // 保存失败且只读属性没能恢复：必须记录下来，由设置界面明确提醒用户检查文件属性，
     // 不能像以前那样忽略返回值，让用户以为失败保存完全没有动过正式文件。
     g_readonlyRestoreFailed = true;
    }
   }
  }
 }
 if (moved) {
  // 先刷新正式 INI 的 profile 缓存并处理跨日用量清零：此时文件仍是可写的新副本，
  // 随后再恢复用户原来的只读属性，避免 FlushIniCache/用量清零在只读文件上失败。
  FlushIniCache(iniPath);
  // 只有正式文件替换成功后才清除“解密失败”标记，避免保存失败却让界面误以为密钥已恢复。
  if (clearSecretId) g_decryptFailedSecretId = false;
  if (clearSecretKey) g_decryptFailedSecretKey = false;
  if (clearLlmKey) g_decryptFailedLlmKey = false;
  // 保存已证明配置目录可写，顺带刷新跨日用量清零状态，避免旧的“可能无写入权限”提示长期残留。
  g_usageResetFailed = !ResetUsageIfNeeded();
  // 只读属性是用户主动设置的，所有需要写入的收尾完成后再恢复，保持“临时清除”的语义。
  g_readonlyRestoreFailed = false;
  if (clearedReadonlyForReplace && attrs != INVALID_FILE_ATTRIBUTES) {
   if (!::SetFileAttributesW(iniPath.c_str(), attrs)) {
    // 保存内容已经成功；仅记录属性恢复失败，由设置界面提醒用户检查文件权限。
    g_readonlyRestoreFailed = true;
   }
  }
  return true;
 }

 // 原子替换失败（例如正式 INI 正被其它程序以不共享删除方式打开）时，不再回退为逐字段直接写正式文件：
 // 逐字段写入一旦中途失败会留下新旧字段混合的 INI，破坏配置一致性。这里直接清理临时副本并报告保存失败，
 // 正式 INI 保持原样；用户关闭占用程序后重试即可。
 ::DeleteFileW(tempPath.c_str());
 return false;
}

QuotaStatus TryConsumeEval(int dailyLimit) {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 200);
 int used = 0;
 // 损坏/空/缺失的计数绝不能回退成 0，否则一次半写入就会重置当日额度。
 if (!ReadQuotaCount(L"eval_count", used)) return QuotaStatus::WriteFailed;
 if (used >= 0x7FFFFFFF) return QuotaStatus::WriteFailed;
 if (used >= limit) return QuotaStatus::LimitReached;
 if (!SetIniInt(L"usage", L"eval_count", used + 1)) return QuotaStatus::WriteFailed;
 return QuotaStatus::Ok;
}

QuotaStatus TryConsumeLlm(int dailyLimit) {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return QuotaStatus::WriteFailed;
 int limit = SafeLimit(dailyLimit, 50);
 int used = 0;
 if (!ReadQuotaCount(L"llm_count", used)) return QuotaStatus::WriteFailed;
 if (used >= 0x7FFFFFFF) return QuotaStatus::WriteFailed;
 if (used >= limit) return QuotaStatus::LimitReached;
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
 if (!lock.Locked() || !ResetUsageIfNeeded()) return -1;
 int used = 0;
 return ReadQuotaCount(L"eval_count", used) ? used : -1;
}

int GetLlmUsedToday() {
 ScopedQuotaLock lock;
 if (!lock.Locked() || !ResetUsageIfNeeded()) return -1;
 int used = 0;
 return ReadQuotaCount(L"llm_count", used) ? used : -1;
}

bool ConfigHasDecryptFailure() {
 return g_decryptFailedSecretId || g_decryptFailedSecretKey || g_decryptFailedLlmKey;
}

bool ConfigUsageResetFailed() {
 return g_usageResetFailed;
}

bool ConfigReadonlyRestoreFailed() {
 return g_readonlyRestoreFailed;
}

std::wstring GetUsageText(const Limits& limits) {
 // 同一把跨进程配额锁内一次读出两项计数，避免两次加锁之间另一实例/后台线程修改导致快照不一致。
 // 计数损坏或跨日清零失败时显示“?”，与预扣路径 fail-closed 保持一致，避免把损坏误显示成 0 次。
 bool evalOk = false;
 bool llmOk = false;
 int evalUsed = 0;
 int llmUsed = 0;
 {
  // 界面刷新不能因为另一个实例持锁而冻结数秒，短暂等待失败后显示“?”即可。
  ScopedQuotaLock lock(100);
  if (lock.Locked() && ResetUsageIfNeeded()) {
   evalOk = ReadQuotaCount(L"eval_count", evalUsed);
   llmOk = ReadQuotaCount(L"llm_count", llmUsed);
  }
 }
 wchar_t evalBuf[24] = {};
 wchar_t llmBuf[24] = {};
 if (evalOk) _snwprintf_s(evalBuf, _TRUNCATE, L"%d", evalUsed);
 else { evalBuf[0] = L'?'; evalBuf[1] = L'\0'; }
 if (llmOk) _snwprintf_s(llmBuf, _TRUNCATE, L"%d", llmUsed);
 else { llmBuf[0] = L'?'; llmBuf[1] = L'\0'; }
 wchar_t buf[160] = {};
 _snwprintf_s(buf, _TRUNCATE, L"评测 %ls/%d · 大模型 %ls/%d",
  evalBuf, limits.dailyEvalLimit, llmBuf, limits.dailyLlmLimit);
 return buf;
}