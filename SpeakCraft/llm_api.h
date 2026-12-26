#pragma once
#include <string>
#include <vector>

#include "config_ini.h"

enum class LlmModelKind {
    Text,       // 纯文本模型
    Multimodal  // 多模态模型（支持音频输入）
};

struct LlmResult {
    bool success = false;
    // 请求是否可能已经被服务端处理并计费（发出后超时/断开/5xx/响应解析失败、408/409/425/429 等为 true；
    // 本地校验失败、发送前失败或明确不计费的 4xx 白名单为 false）。
    bool mayHaveBeenBilled = false;
    std::wstring error;
    std::wstring content;
};

// 模型智能检测：根据配置的 model_type 与模型名自动识别纯文本/多模态模型
LlmModelKind DetectModelKind(const LlmConfig& cfg);

// 纯文本调用（课文跟读模式，极致省钱：只传评测 JSON + 标准句）
// requestAttempted：可选输出参数，若函数异常逃出，用于判断是否已经进入网络发送阶段。
LlmResult AskText(const LlmConfig& cfg, const std::wstring& prompt,
                  bool* requestAttempted = nullptr);

// 多模态音频调用（仅自由对话模式启用；非多模态模型会被拒绝）。
// history：此前各轮助手的回复文本（时间顺序，旧→新），用于维持多轮对话上下文。
// requestAttempted：可选输出参数，若函数异常逃出，用于判断是否已经进入网络发送阶段。
LlmResult AskAudio(const LlmConfig& cfg, const std::wstring& prompt,
                   const std::string& audioBase64,
                   const std::vector<std::wstring>& history = {},
                   bool* requestAttempted = nullptr);
