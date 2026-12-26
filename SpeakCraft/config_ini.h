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
 // 以下 version/region 仅为兼容旧版配置文件的读写保留；新版腾讯智聆 WebSocket 协议不使用这两个字段。
 std::wstring version = L"2018-07-24";
 std::wstring region = L"ap-guangzhou";
 int timeoutMs = 60000;
 // 业务参数放到配置内
 int serverEngineType = 2; // 1=16k_zh 中文标准版；2=16k_en 英文标准版
 int evalMode = 1; // 1=句子评测模式
};

// 大模型接口配置（OpenAI 兼容，自动检测模型类型）
struct LlmConfig
{
 std::wstring apiKey;
 std::wstring endpoint = L"https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
 std::wstring model = L"qwen-omni-flash";
 std::wstring modelType = L"auto"; // auto / text / multimodal
 int timeoutMs = 120000;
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
// 保存配置；返回 false 表示至少有一项写入失败（例如 exe 目录无写权限）。
bool SaveConfig(const EvalConfig& eval, const LlmConfig& llm, const Limits& limits);

// 计费安全防护：本地每日用量统计与上限校验。
// 结果必须区分“达到上限”和“统计文件写入失败”，否则只读目录会被误报为次数超限。
enum class QuotaStatus
{
 Ok = 0,
 LimitReached,
 WriteFailed
};

QuotaStatus TryConsumeEval(int dailyLimit);
QuotaStatus TryConsumeLlm(int dailyLimit);
// 仅在确定请求尚未发出、服务端未进入计费流程时退还本次预扣额度；已经发出后的超时/断开/5xx 不退还。
void RefundEval();
void RefundLlm();
// 返回今日已用次数；返回 -1 表示计数损坏、跨日重置失败或本地锁不可用。
int GetEvalUsedToday();
int GetLlmUsedToday();
std::wstring GetUsageText(const Limits& limits);

// 本次 LoadConfig 是否有 dpapi: 密文解密失败（配置可能被复制到其他 Windows 用户/电脑，或密文损坏）。
// 解密失败的密钥在界面上为空；在用户重新填写前 SaveConfig 不会用空串覆盖原密文。
bool ConfigHasDecryptFailure();

// 加载配置时跨日用量清零是否失败（例如 exe 目录只读或无写权限）。
bool ConfigUsageResetFailed();

// 最近一次 SaveConfig 是否在保存成功后未能恢复 INI 原有的只读属性。
bool ConfigReadonlyRestoreFailed();
