#pragma once
#include <string>

// 口语评测接口配置（默认腾讯智聆 SOE，可替换为其他兼容服务商）
struct EvalConfig
{
 // 服务商标识：ini配置使用 tencent_soen，分发函数匹配该值
 std::wstring provider = L"tencent_soen";
 std::wstring secretId;
 std::wstring secretKey;
 std::wstring endpoint = L"soe.cloud.tencent.com"; // 新版智聆口语评测 WebSocket 域名
 std::wstring appId;
 std::wstring version = L"2018-07-24";
 std::wstring region = L"ap-guangzhou"; // 地域参数（SOEN 必填，默认广州）
 int timeoutMs = 15000;
 // 业务参数放到配置内
 int serverEngineType = 2; // 1=16k_zh 中文标准版；2=16k_en 英文标准版
 int evalMode = 1; // 1=句子评测模式
};

// 大模型接口配置（OpenAI 兼容，自动检测模型类型）
struct LlmConfig
{
 std::wstring apiKey;
 std::wstring endpoint = L"https://dashscope.aliyuncs.com/compatible-mode/v1";
 std::wstring model = L"qwen-omni-flash";
 std::wstring modelType = L"auto"; // auto / text / multimodal
 int timeoutMs = 30000;
 bool feedbackEnabled = true; // 是否在评测后生成 AI 教学点评
};

struct Limits
{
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
