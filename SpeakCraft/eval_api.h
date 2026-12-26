#pragma once
#include <cstdint>
#include <string>
#include <vector>

// 前向声明，结构体定义在 config_ini.h
struct EvalConfig;

struct EvalWord
{
    std::wstring word;
    double accuracy{ 0 };
    double fluency{ 0 };
    int matchTag{ -1 };
};

struct EvalResult
{
    bool success{ false };
    // 音频是否已经成功发出。发出后服务端可能已经处理/计费，网络超时等失败不应退还本地每日额度。
    bool mayHaveBeenBilled{ false };
    std::wstring error;
    std::string rawJson;
    double accuracy{ 0.0 };
    double fluency{ 0.0 };
    double completeness{ 0.0 };
    double totalScore{ 0.0 };
    std::vector<EvalWord> words;
};

// appIdStr：ini读出的字符串格式AppID，函数内部转ull
EvalResult EvaluateSpeech(const EvalConfig& cfg,
    const std::wstring& appIdStr,
    const std::wstring& refText,
    const std::vector<uint8_t>& wavData,
    // 是否已经尝试向服务端发送音频；仅在异常逃出函数时用于调用方准确判断额度是否应退还。
    bool* requestAttempted = nullptr);
