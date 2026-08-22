#pragma once
#include <string>
#include <vector>

#include "config_ini.h"

struct EvalWord {
    std::wstring word;
    double accuracy = 0.0;
    double fluency = 0.0;
    int matchTag = -1; // 0=正确 1=漏读 2=错读
};

struct EvalResult {
    bool success = false;
    std::wstring error;
    double totalScore = 0.0;
    double accuracy = 0.0;
    double fluency = 0.0;
    double completeness = 0.0;
    std::vector<EvalWord> words;
    std::string rawJson; // 原始评测 JSON，供大模型点评使用
};

// 口语评测统一入口。当前默认实现为腾讯智聆（SOE），
// 通过 EvalConfig 可替换 endpoint / 密钥，其他厂商可仿照本文件实现同一接口。
EvalResult EvaluateSpeech(const EvalConfig& cfg,
                          const std::wstring& refText,
                          const std::vector<uint8_t>& wavData);
