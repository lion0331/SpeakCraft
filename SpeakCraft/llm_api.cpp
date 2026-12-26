#include "llm_api.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <exception>
#include <new>
#include <vector>

#include "http_winhttp.h"
#include "json.hpp"

namespace {

std::wstring ToLower(std::wstring s) {
 for (auto& c : s) c = static_cast<wchar_t>(::towlower(c));
 return s;
}

std::wstring TrimWs(const std::wstring& s) {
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

std::wstring NormalizeEndpoint(const std::wstring& endpoint) {
 std::wstring url = TrimWs(endpoint);
 if (url.empty()) return url;

 if (url.find(L"://") == std::wstring::npos) url = L"https://" + url;

 size_t schemePos = url.find(L"://");
 size_t hostStart = (schemePos == std::wstring::npos) ? 0 : schemePos + 3;

 // 分离 scheme://host、path、query；允许 endpoint 带 ?foo=bar，避免把查询串拼到路径末尾失效。
 std::wstring query;
 size_t hashPos = url.find(L'#', hostStart);
 if (hashPos != std::wstring::npos) url = url.substr(0, hashPos);
 size_t qPos = url.find(L'?', hostStart);
 if (qPos != std::wstring::npos) {
  query = url.substr(qPos);
  url = url.substr(0, qPos);
 }
 size_t pathStart = url.find(L'/', hostStart);

 std::wstring base = (pathStart == std::wstring::npos) ? url : url.substr(0, pathStart);
 std::wstring path = (pathStart == std::wstring::npos) ? L"" : url.substr(pathStart);

 // 去掉 path 末尾多余的斜杠。
 while (!path.empty() && path.back() == L'/') path.pop_back();

 std::wstring hostPort = base;
 const size_t baseScheme = hostPort.find(L"://");
 if (baseScheme != std::wstring::npos) hostPort = hostPort.substr(baseScheme + 3);
 const size_t atPos = hostPort.rfind(L'@');
 if (atPos != std::wstring::npos) hostPort = hostPort.substr(atPos + 1);
 std::wstring host;
 if (!hostPort.empty() && hostPort.front() == L'[') {
  const size_t close = hostPort.find(L']');
  host = (close == std::wstring::npos) ? hostPort : hostPort.substr(0, close + 1);
 } else {
  const size_t colon = hostPort.find(L':');
  host = (colon == std::wstring::npos) ? hostPort : hostPort.substr(0, colon);
 }
 const bool isDashScope = ToLower(host) == L"dashscope.aliyuncs.com";

 // 阿里云百炼 DashScope 的 OpenAI 兼容路径必须带 /compatible-mode/v1。
 // 仅当用户只填了域名/根路径时自动补全，避免把用户明确填写的其他路径拼坏。
 if (isDashScope && path.empty()) {
  path = L"/compatible-mode/v1";
 }
 // 只填到 /compatible-mode 时同样补上 /v1，避免拼成 /compatible-mode/chat/completions。
 // 用户按普通 OpenAI 习惯只填 /v1（或 /v1/chat/completions）时，同样补全为百炼兼容路径，
 // 避免请求落到不存在的 https://dashscope.aliyuncs.com/v1/chat/completions。
 const std::wstring lowerPath = ToLower(path);
 if (isDashScope && lowerPath == L"/compatible-mode") {
  path += L"/v1";
 } else if (isDashScope && lowerPath == L"/v1") {
  path = L"/compatible-mode/v1";
 } else if (isDashScope && lowerPath == L"/v1/chat/completions") {
  path = L"/compatible-mode/v1/chat/completions";
 }

 // 如果用户填的是 .../v1 之类的 base，则补 /chat/completions；
 // 已经包含 /chat/completions（不区分大小写）则保持原样。
 if (ToLower(path).find(L"/chat/completions") == std::wstring::npos) {
  path += L"/chat/completions";
 }

 return base + path + query;
}

bool IsInsecureRemoteUrl(const std::wstring& url) {
 std::wstring lower = ToLower(url);
 if (lower.rfind(L"http://", 0) != 0) return false;
 std::wstring hostPort = lower.substr(7);
 // 与 ParseUrl 保持一致：fragment/query/path 都不属于 host:port。
 // 必须先截掉 # 再处理 userinfo，否则 http://evil.com#@localhost 会把 @localhost
 // 误当成 userinfo，把真实主机误判成 localhost。
 size_t end = hostPort.find_first_of(L"/?#");
 if (end != std::wstring::npos) hostPort = hostPort.substr(0, end);
 // 与 HttpPost/ParseUrl 的解析规则保持一致：先去掉 userinfo，再判断真实主机。
 // 否则 http://localhost:80@evil.com 会被误判为本机地址而允许明文发送 API Key。
 size_t at = hostPort.rfind(L'@');
 if (at != std::wstring::npos) hostPort = hostPort.substr(at + 1);
 if (hostPort.empty()) return true;
 if (hostPort.size() >= 2 && hostPort.front() == L'[') {
  size_t close = hostPort.find(L']');
  if (close != std::wstring::npos) hostPort = hostPort.substr(0, close + 1);
 } else {
  size_t colon = hostPort.find(L':');
  if (colon != std::wstring::npos) hostPort = hostPort.substr(0, colon);
 }
 return hostPort != L"localhost" && hostPort != L"127.0.0.1" && hostPort != L"[::1]" && hostPort != L"::1";
}

bool ContainsAny(const std::wstring& lowerModel, const std::vector<std::wstring>& keys) {
 for (const auto& k : keys) {
 if (lowerModel.find(k) != std::wstring::npos) return true;
 }
 return false;
}

// 短关键字需要按模型名分隔符边界匹配，避免普通单词中偶然出现 "vl" 被误判为多模态。
bool ContainsModelToken(const std::wstring& lowerModel, const std::wstring& token) {
 size_t pos = 0;
 while ((pos = lowerModel.find(token, pos)) != std::wstring::npos) {
  const bool leftOk = pos == 0 || !std::iswalnum(lowerModel[pos - 1]);
  const size_t end = pos + token.size();
  const bool rightOk = end >= lowerModel.size() || !std::iswalnum(lowerModel[end]);
  if (leftOk && rightOk) return true;
  pos = end;
 }
 return false;
}

std::wstring CapHistoryText(const std::wstring& s) {
 constexpr size_t kMaxHistoryChars = 8000;
 if (s.size() <= kMaxHistoryChars) return s;
 size_t cut = kMaxHistoryChars - 1; // 末尾还要追加一个省略号，总长度不超过 8000
 if (cut > 0 && s[cut - 1] >= 0xD800 && s[cut - 1] <= 0xDBFF) --cut;
 std::wstring out = s.substr(0, cut);
 out += L"…";
 return out;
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

std::wstring BodySnippet(const std::string& body) {
 if (body.empty()) return L"";
 const size_t limit = 400;
 size_t cut = std::min<size_t>(body.size(), limit);
 // 截断到 400 字节时退回 UTF-8 字符边界，避免把中文等多字节字符切成半个产生乱码。
 if (cut < body.size()) {
  while (cut > 0 && (static_cast<unsigned char>(body[cut]) & 0xC0) == 0x80) --cut;
 }
 std::wstring text = nlohmann::utf8_to_wide(body.substr(0, cut));
 if (cut < body.size()) text += L"…";
 return text;
}

std::wstring HttpErrorText(const std::wstring& prefix, const HttpResponse& http) {
 std::wstring msg = prefix + L" HTTP " + std::to_wstring(http.status);
 if (!http.url.empty()) msg += L"\n请求地址: " + http.url;
 if (!http.body.empty()) msg += L"\n响应内容: " + BodySnippet(http.body);
 return msg;
}

// 解析 OpenAI 兼容响应；成功返回 true 并写入 content，否则写入 error。
bool ParseCompletionResponse(const HttpResponse& http, const std::wstring& label, LlmResult& result) {
 result.success = false;
 result.mayHaveBeenBilled = http.requestMayHaveBeenBilled;
 try {
 if (!http.ok) {
  result.error = label + L"网络请求失败: " + http.error;
  if (!http.url.empty()) result.error += L"\n请求地址: " + http.url;
  return false;
 }
 if (http.status != 200) {
  result.error = HttpErrorText(label + L"接口", http);
  return false;
 }
 nlohmann::json root = nlohmann::json::parse(http.body);
 // 某些兼容接口会在成功响应中带 "error": null，只有非空 error 才是真错误。
 if (root.contains("error") && !root["error"].is_null()) {
  const nlohmann::json& e = root["error"];
  std::string msg = "unknown error";
  if (e.is_object()) {
   const std::string m = e.value<std::string>("message", "");
   if (!m.empty()) msg = m;
  } else if (e.is_string()) {
   const std::string m = e.get<std::string>();
   if (!m.empty()) msg = m;
  }
  result.error = label + L"接口错误: " + nlohmann::utf8_to_wide(msg);
  return false;
 }
 result.content = ExtractContent(root);
 // 纯空白回复不算有效内容，避免界面空白却成功扣掉额度。
 if (result.content.find_first_not_of(L" \t\r\n\f\v\u3000") == std::wstring::npos) result.content.clear();
 result.success = !result.content.empty();
 if (!result.success) result.error = label + L"返回内容为空";
 return result.success;
 } catch (const std::exception& ex) {
  result.success = false;
  try {
   result.error = label + L"响应解析失败: " + nlohmann::utf8_to_wide(ex.what());
   if (!http.body.empty()) result.error += L"\n响应内容: " + BodySnippet(http.body);
  } catch (...) {
   try { result.error = label + L"响应解析失败（内存不足或内部异常）"; } catch (...) {}
  }
  return false;
 } catch (...) {
  result.success = false;
  try {
   result.error = label + L"响应解析失败: 未知异常";
   if (!http.body.empty()) result.error += L"\n响应内容: " + BodySnippet(http.body);
  } catch (...) {
   try { result.error = label + L"响应解析失败（内存不足或内部异常）"; } catch (...) {}
  }
  return false;
 }
}

} // namespace

LlmModelKind DetectModelKind(const LlmConfig& cfg) {
 const std::wstring modelType = ToLower(TrimWs(cfg.modelType));
 if (modelType == L"text") return LlmModelKind::Text;
 if (modelType == L"multimodal") return LlmModelKind::Multimodal;

 std::wstring m = ToLower(cfg.model);
 // 多模态模型常见关键字（补充了 llava / minicpm-o / audio 等常见命名）。
 // 4o/4v 较短，按模型名分隔符边界匹配，避免普通模型名中偶然出现这两个字符被误判。
 if (ContainsAny(m, {L"omni", L"audio", L"vision", L"realtime", L"gemini",
 L"pixtral", L"llava", L"minicpm-o", L"minicpm-v", L"internvl", L"deepseek-vl",
 L"step-audio", L"qvq", L"molmo", L"video"}) ||
 ContainsModelToken(m, L"vl") || ContainsModelToken(m, L"4o") || ContainsModelToken(m, L"4v")) {
 return LlmModelKind::Multimodal;
 }
 return LlmModelKind::Text;
}

LlmResult AskText(const LlmConfig& cfg, const std::wstring& prompt, bool* requestAttempted) {
 if (requestAttempted) *requestAttempted = false;
 LlmResult result;
 if (cfg.apiKey.empty()) {
 result.error = L"大模型 API Key 未配置，请到“设置”中填写";
 return result;
 }
 if (cfg.model.empty()) {
 result.error = L"大模型名称未配置";
 return result;
 }

 std::wstring url;
 std::vector<std::pair<std::string, std::string>> headers;
 std::string body;
 try {
  url = NormalizeEndpoint(cfg.endpoint);
  if (IsInsecureRemoteUrl(url)) {
   result.error = L"大模型接口地址是明文 http://，会明文传输 API Key；请改用 https:// 地址。";
   return result;
  }

  const std::string model = nlohmann::wide_to_utf8(cfg.model);
  const std::string content = nlohmann::wide_to_utf8(prompt);

  body = "{\"model\":\"" + nlohmann::json::escape(model) + "\","
   "\"messages\":[{\"role\":\"user\",\"content\":\"" +
   nlohmann::json::escape(content) + "\"}]}";

  headers.emplace_back("Content-Type", "application/json");
  headers.emplace_back("Authorization", "Bearer " + nlohmann::wide_to_utf8(cfg.apiKey));
 } catch (const std::bad_alloc&) {
  result.error = L"准备大模型请求失败：内存不足";
  return result;
 } catch (const std::exception& e) {
  result.error = L"准备大模型请求失败：" + nlohmann::utf8_to_wide(e.what());
  return result;
 } catch (...) {
  result.error = L"准备大模型请求失败";
  return result;
 }

 // 到这里还没发出任何网络请求；上面本地构造失败时 mayHaveBeenBilled 保持 false，调用方会退还额度。
 // 由 HttpPost 在真正调用 WinHttpSendRequest 前标记 requestAttempted。
 HttpResponse http = HttpPost(url, headers, body, cfg.timeoutMs, requestAttempted);
 ParseCompletionResponse(http, L"大模型", result);
 return result;
}

LlmResult AskAudio(const LlmConfig& cfg, const std::wstring& prompt,
 const std::string& audioBase64,
 const std::vector<std::wstring>& history, bool* requestAttempted) {
 if (requestAttempted) *requestAttempted = false;
 LlmResult result;
 std::wstring url;
 std::vector<std::pair<std::string, std::string>> headers;
 std::string body;
 try {
 if (cfg.apiKey.empty()) {
 result.error = L"大模型 API Key 未配置，请到“设置”中填写";
 return result;
 }
 if (cfg.model.empty()) {
 result.error = L"大模型名称未配置";
 return result;
 }
 if (DetectModelKind(cfg) != LlmModelKind::Multimodal) {
 result.error = L"当前配置的模型不是多模态模型，无法进行音频对话。"
 L"请在设置中将模型类型改为“多模态”，或改用 qwen-omni 等音频模型。";
 return result;
 }
 if (audioBase64.empty()) {
 result.error = L"录音数据为空";
 return result;
 }

  url = NormalizeEndpoint(cfg.endpoint);
  if (IsInsecureRemoteUrl(url)) {
   result.error = L"大模型接口地址是明文 http://，会明文传输 API Key 和录音；请改用 https:// 地址。";
   return result;
  }

  const std::string model = nlohmann::wide_to_utf8(cfg.model);
  const std::string text = nlohmann::wide_to_utf8(prompt);

  // 带上历史轮次：每轮用一条占位 user 消息（原始录音未落文本）+ 助手回复，
  // 让模型能看到自己之前的点评，从而继续上下文。
  // 防御性限制历史轮数和单条长度，避免超大回复把下一轮请求体/上下文无限放大。
  constexpr size_t kMaxHistoryTurns = 4;
  std::string messages;
  const size_t historyStart = history.size() > kMaxHistoryTurns ? history.size() - kMaxHistoryTurns : 0;
  for (size_t i = historyStart; i < history.size(); ++i) {
   const std::wstring& h = history[i];
   if (h.find_first_not_of(L" \t\r\n\f\v\u3000") == std::wstring::npos) continue;
   const std::string hU8 = nlohmann::wide_to_utf8(CapHistoryText(h));
   messages += "{\"role\":\"user\",\"content\":\"[上一轮用户口语练习，音频未保存；以下是助手上一轮回复]\"},";
   messages += "{\"role\":\"assistant\",\"content\":\"" + nlohmann::json::escape(hU8) + "\"},";
  }

  // OpenAI 兼容多模态音频格式：content 为数组，附带 input_audio
  body = "{\"model\":\"" + nlohmann::json::escape(model) + "\","
   "\"messages\":[" + messages +
   "{\"role\":\"user\",\"content\":["
   "{\"type\":\"text\",\"text\":\"" + nlohmann::json::escape(text) + "\"},"
   // Base64 字符集只含 A-Z a-z 0-9 + / =，不需要再次做 JSON 转义。
   "{\"type\":\"input_audio\",\"input_audio\":{\"data\":\"" +
   audioBase64 + "\",\"format\":\"wav\"}}]}]}";

  headers.emplace_back("Content-Type", "application/json");
  headers.emplace_back("Authorization", "Bearer " + nlohmann::wide_to_utf8(cfg.apiKey));
 } catch (const std::bad_alloc&) {
  result.error = L"准备大模型请求失败：内存不足";
  return result;
 } catch (const std::exception& e) {
  result.error = L"准备大模型请求失败：" + nlohmann::utf8_to_wide(e.what());
  return result;
 } catch (...) {
  result.error = L"准备大模型请求失败";
  return result;
 }

 // 到这里还没发出任何网络请求；上面本地构造失败时 mayHaveBeenBilled 保持 false，调用方会退还额度。
 // 由 HttpPost 在真正调用 WinHttpSendRequest 前标记 requestAttempted。
 HttpResponse http = HttpPost(url, headers, body, cfg.timeoutMs, requestAttempted);
 ParseCompletionResponse(http, L"多模态大模型", result);
 return result;
}