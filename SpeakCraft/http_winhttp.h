#pragma once
#include <windows.h>
#include <winhttp.h>

#include <string>
#include <utility>
#include <vector>

struct HttpResponse {
    bool ok = false;           // 网络层是否成功
    DWORD status = 0;          // HTTP 状态码
    std::string body;
    std::wstring error;
};

// 以 POST 方式发送请求。headers 为 {名称, 值} 列表（值不含冒号）。
// 内置简单网络失败重试机制，避免一次抖动即失败。
HttpResponse HttpPost(const std::wstring& url,
                      const std::vector<std::pair<std::string, std::string>>& headers,
                      const std::string& body,
                      DWORD timeoutMs);
