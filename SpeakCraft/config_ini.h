#pragma once
#include <string>

// 口语评测接口配置（默认腾讯智聆，可替换为其他兼容服务商）
struct EvalConfig {
    std::wstring provider = L"tencent";
    std::wstring secretId;
    std::wstring secretKey;
    std::wstring endpoint = L"soe.tencentcloudapi.com"; // 腾讯智聆口语评测接口地址（可含 https://）
    std::wstring appId;
    std::wstring version = L"2018-07-24";
    std::wstring region = L"ap-guangzhou";              // 地域参数（SOE 必填，默认广州）
    int timeoutMs = 15000;
};

// 大模型接口配置（OpenAI 兼容，自动检测模型类型）
struct LlmConfig {
    std::wstring apiKey;
    std::wstring endpoint = L"https://dashscope.aliyuncs.com/compatible-mode/v1";
    std::wstring model = L"qwen-omni-flash";
    std::wstring modelType = L"auto"; // auto / text / multimodal
    int timeoutMs = 30000;
};

struct Limits {
    int dailyEvalLimit = 200;
    int dailyLlmLimit = 50;
};

std::wstring GetExeDir();
std::wstring GetIniPath();

void LoadConfig(EvalConfig& eval, LlmConfig& llm, Limits& limits);
void SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits);

// 计费安全防护：本地每日用量统计与上限校验（超限拒绝并返回 false）
bool TryConsumeEval();
bool TryConsumeLlm();
int GetEvalUsedToday();
int GetLlmUsedToday();
std::wstring GetUsageText(const Limits& limits);
