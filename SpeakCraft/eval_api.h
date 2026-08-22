#pragma once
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
    const std::vector<uint8_t>& wavData);
