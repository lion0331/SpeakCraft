#pragma once
#include <string>

namespace base64 {

// 标准 Base64 编码（带填充）
std::string encode(const std::string& input);

} // namespace base64
