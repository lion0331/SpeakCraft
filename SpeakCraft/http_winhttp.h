#pragma once
#include <windows.h>
#include <winhttp.h>

#include <string>
#include <utility>
#include <vector>

struct HttpResponse {
 bool ok = false; // 网络层是否成功
 DWORD status = 0; // HTTP 状态码
 // 请求是否可能已经被服务端处理/计费：发出后超时、断开、5xx、解析失败以及 408/409/425/429 等非白名单 4xx 为 true；
 // 连接发送前失败或明确不计费的 4xx 白名单（400/401/403/404/405/406/411/413/414/415/422）为 false。
 bool requestMayHaveBeenBilled = false;
 std::string body;
 std::wstring error;
 std::wstring url; // 实际请求地址（用于错误提示）
};

// 以 POST 方式发送请求。headers 为 {名称, 值} 列表（值不含冒号）。
// requestAttempted 可选：仅在实际尝试发送请求时置 true，供调用方判断本地准备阶段/发送阶段。
// 内置简单网络失败重试机制，避免一次抖动即失败。
HttpResponse HttpPost(const std::wstring& url,
 const std::vector<std::pair<std::string, std::string>>& headers,
 const std::string& body,
 DWORD timeoutMs,
 bool* requestAttempted = nullptr);
