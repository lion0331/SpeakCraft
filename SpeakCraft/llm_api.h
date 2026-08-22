#pragma once
#include <string>

#include "config_ini.h"

enum class LlmModelKind {
    Text,       // 纯文本模型
    Multimodal  // 多模态模型（支持音频输入）
};

struct LlmResult {
    bool success = false;
    std::wstring error;
    std::wstring content;
};

// 模型智能检测：根据配置的 model_type 与模型名自动识别纯文本/多模态模型
LlmModelKind DetectModelKind(const LlmConfig& cfg);

// 纯文本调用（课文跟读模式，极致省钱：只传评测 JSON + 标准句）
LlmResult AskText(const LlmConfig& cfg, const std::wstring& prompt);

// 多模态音频调用（仅自由对话模式启用；非多模态模型会被拒绝）
LlmResult AskAudio(const LlmConfig& cfg, const std::wstring& prompt, const std::string& audioBase64);
