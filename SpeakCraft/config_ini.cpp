#include "config_ini.h"

#include <windows.h>

#include <cwchar>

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

std::wstring GetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& def) {
    wchar_t buf[4096] = {};
    DWORD n = ::GetPrivateProfileStringW(section, key, def.c_str(), buf, 4096, GetIniPath().c_str());
    if (n == 0) return def;
    return Trim(std::wstring(buf, n));
}

int GetIniInt(const wchar_t* section, const wchar_t* key, int def) {
    return static_cast<int>(::GetPrivateProfileIntW(section, key, def, GetIniPath().c_str()));
}

void SetIniString(const wchar_t* section, const wchar_t* key, const std::wstring& value) {
    ::WritePrivateProfileStringW(section, key, Trim(value).c_str(), GetIniPath().c_str());
}

void SetIniInt(const wchar_t* section, const wchar_t* key, int value) {
    wchar_t buf[32] = {};
    _snwprintf_s(buf, _TRUNCATE, L"%d", value);
    ::WritePrivateProfileStringW(section, key, buf, GetIniPath().c_str());
}

std::wstring TodayString() {
    SYSTEMTIME st = {};
    ::GetLocalTime(&st);
    wchar_t buf[16] = {};
    _snwprintf_s(buf, _TRUNCATE, L"%04d%02d%02d", st.wYear, st.wMonth, st.wDay);
    return buf;
}

void ResetUsageIfNeeded() {
    std::wstring today = TodayString();
    std::wstring stored = GetIniString(L"usage", L"last_date", L"");
    if (stored != today) {
        SetIniString(L"usage", L"last_date", today);
        SetIniInt(L"usage", L"eval_count", 0);
        SetIniInt(L"usage", L"llm_count", 0);
    }
}

} // namespace

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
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
    eval.secretId = GetIniString(L"eval", L"secret_id", L"");
    eval.secretKey = GetIniString(L"eval", L"secret_key", L"");
    eval.endpoint = GetIniString(L"eval", L"endpoint", L"soe.tencentcloudapi.com");
    eval.appId = GetIniString(L"eval", L"app_id", L"");
    eval.version = GetIniString(L"eval", L"version", L"2018-07-24");
    eval.region = GetIniString(L"eval", L"region", L"ap-guangzhou");
    eval.timeoutMs = GetIniInt(L"eval", L"timeout_ms", 15000);
    if (eval.timeoutMs < 1000) eval.timeoutMs = 15000;
    if (eval.timeoutMs > 300000) eval.timeoutMs = 300000;

    // 修正历史版本可能写入的错误域名，避免 404
    if (eval.endpoint.find(L"soe.cloud.tencent.com") != std::wstring::npos ||
        eval.endpoint.find(L"soe.api.qcloud.com") != std::wstring::npos) {
        eval.endpoint = L"soe.tencentcloudapi.com";
    }
    if (eval.provider == L"tencent") eval.provider = L"tencent_soen";
    if (eval.region.empty()) eval.region = L"ap-guangzhou";

    llm.apiKey = GetIniString(L"llm", L"api_key", L"");
    llm.endpoint = GetIniString(L"llm", L"endpoint",
                                L"https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions");
    llm.model = GetIniString(L"llm", L"model", L"qwen-omni-flash");
    llm.modelType = GetIniString(L"llm", L"model_type", L"auto");
    llm.timeoutMs = GetIniInt(L"llm", L"timeout_ms", 30000);
    if (llm.timeoutMs < 1000) llm.timeoutMs = 30000;
    if (llm.timeoutMs > 300000) llm.timeoutMs = 300000;

    limits.dailyEvalLimit = GetIniInt(L"limits", L"daily_eval_limit", 200);
    limits.dailyLlmLimit = GetIniInt(L"limits", L"daily_llm_limit", 50);
    if (limits.dailyEvalLimit <= 0) limits.dailyEvalLimit = 200;
    if (limits.dailyLlmLimit <= 0) limits.dailyLlmLimit = 50;

    ResetUsageIfNeeded();
}

void SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits) {
    SetIniString(L"eval", L"provider", eval.provider);
    SetIniString(L"eval", L"secret_id", eval.secretId);
    SetIniString(L"eval", L"secret_key", eval.secretKey);
    SetIniString(L"eval", L"endpoint", eval.endpoint);
    SetIniString(L"eval", L"app_id", eval.appId);
    SetIniString(L"eval", L"version", eval.version);
    SetIniString(L"eval", L"region", eval.region);
    SetIniInt(L"eval", L"timeout_ms", eval.timeoutMs);

    SetIniString(L"llm", L"api_key", llm.apiKey);
    SetIniString(L"llm", L"endpoint", llm.endpoint);
    SetIniString(L"llm", L"model", llm.model);
    SetIniString(L"llm", L"model_type", llm.modelType);
    SetIniInt(L"llm", L"timeout_ms", llm.timeoutMs);

    SetIniInt(L"limits", L"daily_eval_limit", limits.dailyEvalLimit);
    SetIniInt(L"limits", L"daily_llm_limit", limits.dailyLlmLimit);
}

bool TryConsumeEval() {
    ResetUsageIfNeeded();
    int limit = GetIniInt(L"limits", L"daily_eval_limit", 200);
    if (limit <= 0) limit = 200;
    int used = GetIniInt(L"usage", L"eval_count", 0);
    if (used >= limit) return false;
    SetIniInt(L"usage", L"eval_count", used + 1);
    return true;
}

bool TryConsumeLlm() {
    ResetUsageIfNeeded();
    int limit = GetIniInt(L"limits", L"daily_llm_limit", 50);
    if (limit <= 0) limit = 50;
    int used = GetIniInt(L"usage", L"llm_count", 0);
    if (used >= limit) return false;
    SetIniInt(L"usage", L"llm_count", used + 1);
    return true;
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
    _snwprintf_s(buf, _TRUNCATE, L"今日用量 评测 %d/%d · 大模型 %d/%d",
                 GetEvalUsedToday(), limits.dailyEvalLimit,
                 GetLlmUsedToday(), limits.dailyLlmLimit);
    return buf;
}
