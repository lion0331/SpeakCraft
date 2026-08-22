#include "llm_api.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <vector>

#include "http_winhttp.h"
#include "json.hpp"

namespace {

std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(::towlower(c));
    return s;
}

std::wstring NormalizeEndpoint(const std::wstring& endpoint) {
    std::wstring url = endpoint;
    if (url.find(L"/chat/completions") == std::wstring::npos) {
        if (!url.empty() && url.back() != L'/') url += L'/';
        url += L"chat/completions";
    }
    if (url.find(L"://") == std::wstring::npos) url = L"https://" + url;
    return url;
}

bool ContainsAny(const std::wstring& lowerModel, const std::vector<std::wstring>& keys) {
    for (const auto& k : keys) {
        if (lowerModel.find(k) != std::wstring::npos) return true;
    }
    return false;
}

std::wstring ExtractContent(const nlohmann::json& root) {
    const nlohmann::json& choices = root["choices"];
    if (!choices.is_array() || choices.size() == 0) return L"";
    size_t firstIndex = 0;
    const nlohmann::json& content = choices[firstIndex]["message"]["content"];
    if (content.is_string()) {
        return nlohmann::utf8_to_wide(content.get<std::string>());
    }
    if (content.is_array()) {
        std::wstring text;
        for (size_t i = 0; i < content.size(); ++i) {
            const nlohmann::json& part = content[i];
            if (part.is_object() && part.contains("text")) {
                const nlohmann::json& t = part["text"];
                if (t.is_string()) text += nlohmann::utf8_to_wide(t.get<std::string>());
            }
        }
        return text;
    }
    return L"";
}

} // namespace

LlmModelKind DetectModelKind(const LlmConfig& cfg) {
    if (cfg.modelType == L"text") return LlmModelKind::Text;
    if (cfg.modelType == L"multimodal") return LlmModelKind::Multimodal;

    std::wstring m = ToLower(cfg.model);
    // 多模态模型常见关键字
    if (ContainsAny(m, {L"omni", L"audio", L"vision", L"realtime", L"4o", L"gemini", L"pixtral", L"vl"})) {
        return LlmModelKind::Multimodal;
    }
    return LlmModelKind::Text;
}

LlmResult AskText(const LlmConfig& cfg, const std::wstring& prompt) {
    LlmResult result;
    if (cfg.apiKey.empty()) {
        result.error = L"大模型 API Key 未配置，请到“设置”中填写";
        return result;
    }
    if (cfg.model.empty()) {
        result.error = L"大模型名称未配置";
        return result;
    }

    const std::string model = nlohmann::wide_to_utf8(cfg.model);
    const std::string content = nlohmann::wide_to_utf8(prompt);

    std::string body = "{\"model\":\"" + nlohmann::json::escape(model) + "\","
                       "\"messages\":[{\"role\":\"user\",\"content\":\"" +
                       nlohmann::json::escape(content) + "\"}]}";

    std::vector<std::pair<std::string, std::string>> headers;
    headers.emplace_back("Content-Type", "application/json");
    headers.emplace_back("Authorization", "Bearer " + nlohmann::wide_to_utf8(cfg.apiKey));

    HttpResponse http = HttpPost(NormalizeEndpoint(cfg.endpoint), headers, body, cfg.timeoutMs);
    if (!http.ok) {
        result.error = L"大模型网络请求失败: " + http.error;
        return result;
    }
    if (http.status != 200) {
        result.error = L"大模型接口 HTTP " + std::to_wstring(http.status) + L"\n" +
                       nlohmann::utf8_to_wide(http.body.substr(0, std::min<size_t>(http.body.size(), 400)));
        return result;
    }

    try {
        nlohmann::json root = nlohmann::json::parse(http.body);
        if (root.contains("error")) {
            const nlohmann::json& e = root["error"];
            result.error = L"大模型接口错误: " +
                           nlohmann::utf8_to_wide(e.value<std::string>("message", ""));
            return result;
        }
        result.content = ExtractContent(root);
        result.success = !result.content.empty();
        if (!result.success) result.error = L"大模型返回内容为空";
    } catch (const std::exception& ex) {
        result.error = L"大模型响应解析失败: " + nlohmann::utf8_to_wide(ex.what());
    }
    return result;
}

LlmResult AskAudio(const LlmConfig& cfg, const std::wstring& prompt, const std::string& audioBase64) {
    LlmResult result;
    if (DetectModelKind(cfg) != LlmModelKind::Multimodal) {
        result.error = L"当前配置的模型不是多模态模型，无法进行音频对话。"
                       L"请在设置中将模型类型改为“多模态”，或改用 qwen-omni 等音频模型。";
        return result;
    }
    if (cfg.apiKey.empty()) {
        result.error = L"大模型 API Key 未配置，请到“设置”中填写";
        return result;
    }
    if (audioBase64.empty()) {
        result.error = L"录音数据为空";
        return result;
    }

    const std::string model = nlohmann::wide_to_utf8(cfg.model);
    const std::string text = nlohmann::wide_to_utf8(prompt);

    // OpenAI 兼容多模态音频格式：content 为数组，附带 input_audio
    std::string body = "{\"model\":\"" + nlohmann::json::escape(model) + "\","
                       "\"messages\":[{\"role\":\"user\",\"content\":["
                       "{\"type\":\"text\",\"text\":\"" + nlohmann::json::escape(text) + "\"},"
                       "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"" +
                       nlohmann::json::escape(audioBase64) + "\",\"format\":\"wav\"}}]}]}";

    std::vector<std::pair<std::string, std::string>> headers;
    headers.emplace_back("Content-Type", "application/json");
    headers.emplace_back("Authorization", "Bearer " + nlohmann::wide_to_utf8(cfg.apiKey));

    HttpResponse http = HttpPost(NormalizeEndpoint(cfg.endpoint), headers, body, cfg.timeoutMs);
    if (!http.ok) {
        result.error = L"多模态大模型网络请求失败: " + http.error;
        return result;
    }
    if (http.status != 200) {
        result.error = L"多模态大模型接口 HTTP " + std::to_wstring(http.status) + L"\n" +
                       nlohmann::utf8_to_wide(http.body.substr(0, std::min<size_t>(http.body.size(), 400)));
        return result;
    }

    try {
        nlohmann::json root = nlohmann::json::parse(http.body);
        if (root.contains("error")) {
            const nlohmann::json& e = root["error"];
            result.error = L"多模态大模型接口错误: " +
                           nlohmann::utf8_to_wide(e.value<std::string>("message", ""));
            return result;
        }
        result.content = ExtractContent(root);
        result.success = !result.content.empty();
        if (!result.success) result.error = L"多模态大模型返回内容为空";
    } catch (const std::exception& ex) {
        result.error = L"多模态大模型响应解析失败: " + nlohmann::utf8_to_wide(ex.what());
    }
    return result;
}
