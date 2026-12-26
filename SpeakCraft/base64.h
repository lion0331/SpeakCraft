#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace base64 {

// 标准 Base64 编码（带填充）
std::string encode(const std::string& input);
std::string encode(const uint8_t* data, size_t len);

} // namespace base64
