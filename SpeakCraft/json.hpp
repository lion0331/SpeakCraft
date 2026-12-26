#pragma once
// ============================================================================
//  json.hpp - 轻量级单头文件 JSON 解析器
//
//  提供与 nlohmann/json 兼容的常用子集 API（parse / operator[] / get<T> /
//  is_* / contains / value / escape）。本项目仅使用该子集。
//
//  注意：这是项目自带的轻量实现，额外提供 utf8_to_wide / wide_to_utf8 /
//  json::escape / std::wstring 构造等本项目专用扩展，不能与官方 nlohmann/json.hpp
//  直接互换（若改用官方库，需要修改 llm_api.cpp / eval_api.cpp / book_json.cpp 中的扩展调用）。
// ============================================================================

#include <windows.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace nlohmann {

// ---- 字符串转换辅助（Windows） -------------------------------------------
inline std::wstring utf8_to_wide(const std::string& utf8) {
    if (utf8.empty()) return L"";
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) return L"";
    int len = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
    if (len <= 0) return L"";
    std::wstring out(len, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), out.data(), len);
    return out;
}

inline std::string wide_to_utf8(const std::wstring& wide) {
    if (wide.empty()) return "";
    if (wide.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) return "";
    int len = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return "";
    std::string out(len, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), (int)wide.size(), out.data(), len, nullptr, nullptr);
    return out;
}

class json {
public:
    using array_t = std::vector<json>;
    using object_t = std::map<std::string, json>;

private:
    using value_t = std::variant<std::nullptr_t, bool, int64_t, double, std::string, array_t, object_t>;
    value_t m_value;

public:
    json() : m_value(nullptr) {}
    json(std::nullptr_t) : m_value(nullptr) {}
    json(bool v) : m_value(v) {}
    json(int v) : m_value(static_cast<int64_t>(v)) {}
    json(unsigned v) : m_value(static_cast<int64_t>(v)) {}
    json(int64_t v) : m_value(v) {}
    json(double v) : m_value(v) {}
    json(const char* v) : m_value(std::string(v ? v : "")) {}
    json(const std::string& v) : m_value(v) {}
    json(const std::wstring& v) : m_value(wide_to_utf8(v)) {}

    bool is_null() const { return std::holds_alternative<std::nullptr_t>(m_value); }
    bool is_boolean() const { return std::holds_alternative<bool>(m_value); }
    bool is_number() const {
        return std::holds_alternative<int64_t>(m_value) || std::holds_alternative<double>(m_value);
    }
    bool is_string() const { return std::holds_alternative<std::string>(m_value); }
    bool is_array() const { return std::holds_alternative<array_t>(m_value); }
    bool is_object() const { return std::holds_alternative<object_t>(m_value); }

    size_t size() const {
        if (const auto* p = std::get_if<array_t>(&m_value)) return p->size();
        if (const auto* p = std::get_if<object_t>(&m_value)) return p->size();
        if (is_null()) return 0;
        throw std::runtime_error("json::size() called on scalar value");
    }

    bool contains(const std::string& key) const {
        const auto* p = std::get_if<object_t>(&m_value);
        return p != nullptr && p->find(key) != p->end();
    }

    // 只允许对已有对象做下标访问；非对象时抛错，而不是静默把标量/数组转成空对象，
    // 避免后续维护时误把解析失败的标量当对象读写。
    json& operator[](const char* key) {
        auto* p = std::get_if<object_t>(&m_value);
        if (!p) throw std::runtime_error("json: object subscript on non-object");
        return (*p)[key];
    }

    const json& operator[](const char* key) const {
        static const json null_json;
        const auto* p = std::get_if<object_t>(&m_value);
        if (!p) return null_json;
        auto it = p->find(key);
        if (it == p->end()) return null_json;
        return it->second;
    }

    json& operator[](size_t idx) {
        auto* p = std::get_if<array_t>(&m_value);
        if (!p) throw std::runtime_error("json: indexed access on non-array");
        if (idx >= p->size()) p->resize(idx + 1);
        return (*p)[idx];
    }

    const json& operator[](size_t idx) const {
        static const json null_json;
        const auto* p = std::get_if<array_t>(&m_value);
        if (!p || idx >= p->size()) return null_json;
        return (*p)[idx];
    }

    // ---- nlohmann 风格取值 -------------------------------------------------
    template <typename T>
    T get() const {
        if constexpr (std::is_same_v<T, std::string>) {
            if (const auto* p = std::get_if<std::string>(&m_value)) return *p;
            if (const auto* p = std::get_if<int64_t>(&m_value)) return std::to_string(*p);
            if (const auto* p = std::get_if<double>(&m_value)) return std::to_string(*p);
            if (const auto* p = std::get_if<bool>(&m_value)) return *p ? "true" : "false";
            throw std::runtime_error("json: value is not a string");
        } else if constexpr (std::is_same_v<T, int>) {
            if (const auto* p = std::get_if<int64_t>(&m_value)) {
                if (*p < (std::numeric_limits<int>::min)() || *p > (std::numeric_limits<int>::max)())
                    throw std::runtime_error("json: integer out of int range");
                return static_cast<int>(*p);
            }
            if (const auto* p = std::get_if<double>(&m_value)) {
                if (!std::isfinite(*p) || std::floor(*p) != *p ||
                    *p < static_cast<double>((std::numeric_limits<int>::min)()) ||
                    *p > static_cast<double>((std::numeric_limits<int>::max)()))
                    throw std::runtime_error("json: number is not an integer in int range");
                return static_cast<int>(*p);
            }
            if (const auto* p = std::get_if<bool>(&m_value)) {
                (void)p;
                throw std::runtime_error("json: value is not an integer");
            }
            throw std::runtime_error("json: value is not an integer");
        } else if constexpr (std::is_same_v<T, int64_t>) {
            if (const auto* p = std::get_if<int64_t>(&m_value)) return *p;
            if (const auto* p = std::get_if<double>(&m_value)) {
                if (!std::isfinite(*p) || std::floor(*p) != *p ||
                    *p < static_cast<double>((std::numeric_limits<int64_t>::min)()) ||
                    *p >= 9223372036854775808.0) // 2^63 超出 int64_t 上界
                    throw std::runtime_error("json: number is not an integer in int64 range");
                return static_cast<int64_t>(*p);
            }
            throw std::runtime_error("json: value is not an integer");
        } else if constexpr (std::is_same_v<T, double>) {
            if (const auto* p = std::get_if<double>(&m_value)) return *p;
            if (const auto* p = std::get_if<int64_t>(&m_value)) return static_cast<double>(*p);
            throw std::runtime_error("json: value is not a number");
        } else if constexpr (std::is_same_v<T, bool>) {
            if (const auto* p = std::get_if<bool>(&m_value)) return *p;
            throw std::runtime_error("json: value is not a boolean");
        } else {
            static_assert(std::is_same_v<T, std::string>, "json::get<T> unsupported type");
        }
    }

    // 带默认值的取值，类型不符时返回默认值
    template <typename T>
    T value(const char* key, const T& def) const {
        const auto* p = std::get_if<object_t>(&m_value);
        if (!p) return def;
        auto it = p->find(key);
        if (it == p->end()) return def;
        try {
            return it->second.get<T>();
        } catch (...) {
            return def;
        }
    }

    // ---- JSON 字符串转义（用于手工拼装请求体） ------------------------------
    static std::string escape(const std::string& s) {
        std::string out;
        out.reserve(s.size() + 16);
        for (size_t i = 0; i < s.size();) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c < 0x80) {
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\b': out += "\\b"; break;
                    case '\f': out += "\\f"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (c < 0x20) {
                            char buf[8];
                            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                            out += buf;
                        } else {
                            out += static_cast<char>(c);
                        }
                }
                ++i;
                continue;
            }
            // 校验多字节 UTF-8；非法字节替换成 U+FFFD，避免拼出服务端/浏览器无法解析的 JSON。
            size_t len = 0;
            uint32_t cp = 0;
            if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
            else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
            else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
            else { out += "\\ufffd"; ++i; continue; }
            if (i + len > s.size()) { out += "\\ufffd"; ++i; continue; }
            bool valid = true;
            for (size_t k = 1; k < len; ++k) {
                const unsigned char cc = static_cast<unsigned char>(s[i + k]);
                if ((cc & 0xC0) != 0x80) { valid = false; break; }
                cp = (cp << 6) | (cc & 0x3F);
            }
            if (!valid || (len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
                (len == 4 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                out += "\\ufffd";
                ++i;
                continue;
            }
            out.append(s, i, len);
            i += len;
        }
        return out;
    }

    static json parse(const std::string& text);

private:
    static constexpr int kMaxDepth = 512;

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out += static_cast<char>(cp);
        } else if (cp <= 0x7FF) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp <= 0xFFFF) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    static void skip_ws(const std::string& s, size_t& i) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
    }

    static std::string parse_string(const std::string& s, size_t& i) {
        if (i >= s.size() || s[i] != '"') throw std::runtime_error("json: expected string");
        ++i;
        std::string out;
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return out;
            if (c != '\\') {
                const unsigned char uc = static_cast<unsigned char>(c);
                // RFC 8259 禁止字符串中出现未转义的 U+0000~U+001F 控制字符。
                if (uc < 0x20)
                    throw std::runtime_error("json: unescaped control character in string");
                if (uc < 0x80) {
                    out += c;
                    continue;
                }
                // 校验原始 UTF-8 字节序列，拒绝孤立续字节、过长编码、代理项与超范围码点。
                size_t need = 0;
                uint32_t cp = 0;
                if ((uc & 0xE0) == 0xC0) { need = 1; cp = uc & 0x1F; }
                else if ((uc & 0xF0) == 0xE0) { need = 2; cp = uc & 0x0F; }
                else if ((uc & 0xF8) == 0xF0) { need = 3; cp = uc & 0x07; }
                else throw std::runtime_error("json: invalid utf-8 leading byte");
                if (i + need > s.size()) throw std::runtime_error("json: truncated utf-8 sequence");
                const size_t start = i - 1;
                for (size_t k = 0; k < need; ++k) {
                    const unsigned char cc = static_cast<unsigned char>(s[i++]);
                    if ((cc & 0xC0) != 0x80) throw std::runtime_error("json: invalid utf-8 continuation byte");
                    cp = (cp << 6) | (cc & 0x3F);
                }
                const uint32_t minCp = need == 1 ? 0x80u : (need == 2 ? 0x800u : 0x10000u);
                if (cp < minCp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
                    throw std::runtime_error("json: invalid utf-8 code point");
                out.append(s, start, 1 + need);
                continue;
            }
            if (i >= s.size()) throw std::runtime_error("json: bad escape");
            char e = s[i++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    if (i + 4 > s.size()) throw std::runtime_error("json: bad unicode escape");
                    uint32_t cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = s[i++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (h - 'A' + 10);
                        else throw std::runtime_error("json: bad unicode hex");
                    }
                    // 处理代理对；不允许孤立代理项（否则会生成非法 UTF-8）。
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (!(i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u')) {
                            throw std::runtime_error("json: lone high surrogate");
                        }
                        uint32_t lo = 0;
                        size_t j = i + 2;
                        for (int k = 0; k < 4; ++k) {
                            char h = s[j++];
                            lo <<= 4;
                            if (h >= '0' && h <= '9') lo |= (h - '0');
                            else if (h >= 'a' && h <= 'f') lo |= (h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') lo |= (h - 'A' + 10);
                            else throw std::runtime_error("json: bad unicode hex");
                        }
                        if (lo < 0xDC00 || lo > 0xDFFF) {
                            throw std::runtime_error("json: invalid low surrogate");
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i = j;
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        throw std::runtime_error("json: lone low surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    throw std::runtime_error("json: bad escape char");
            }
        }
        throw std::runtime_error("json: unterminated string");
    }

    static json parse_value(const std::string& s, size_t& i, int depth) {
        if (depth > kMaxDepth) throw std::runtime_error("json: nesting too deep");
        skip_ws(s, i);
        if (i >= s.size()) throw std::runtime_error("json: unexpected end");
        char c = s[i];
        if (c == '{') {
            ++i;
            json obj;
            obj.m_value = object_t{};
            auto* p = std::get_if<object_t>(&obj.m_value);
            skip_ws(s, i);
            if (i < s.size() && s[i] == '}') { ++i; return obj; }
            while (i < s.size()) {
                skip_ws(s, i);
                std::string key = parse_string(s, i);
                skip_ws(s, i);
                if (i >= s.size() || s[i] != ':') throw std::runtime_error("json: expected ':'");
                ++i;
                json val = parse_value(s, i, depth + 1);
                (*p)[key] = std::move(val);
                skip_ws(s, i);
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == '}') { ++i; return obj; }
                throw std::runtime_error("json: expected ',' or '}'");
            }
            throw std::runtime_error("json: unterminated object");
        }
        if (c == '[') {
            ++i;
            json arr;
            arr.m_value = array_t{};
            auto* p = std::get_if<array_t>(&arr.m_value);
            skip_ws(s, i);
            if (i < s.size() && s[i] == ']') { ++i; return arr; }
            while (i < s.size()) {
                json val = parse_value(s, i, depth + 1);
                p->push_back(std::move(val));
                skip_ws(s, i);
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == ']') { ++i; return arr; }
                throw std::runtime_error("json: expected ',' or ']'");
            }
            throw std::runtime_error("json: unterminated array");
        }
        if (c == '"') return json(parse_string(s, i));
        if (s.compare(i, 4, "true") == 0) { i += 4; return json(true); }
        if (s.compare(i, 5, "false") == 0) { i += 5; return json(false); }
        if (s.compare(i, 4, "null") == 0) { i += 4; return json(nullptr); }

        // number（严格 RFC 8259 语法：可选负号、整数、可选小数、可选指数）
        auto isDigit = [](char ch) { return ch >= '0' && ch <= '9'; };
        const size_t start = i;
        if (i < s.size() && s[i] == '-') ++i;
        if (i >= s.size() || !isDigit(s[i])) throw std::runtime_error("json: invalid number");
        if (s[i] == '0') {
            ++i;
        } else {
            while (i < s.size() && isDigit(s[i])) ++i;
        }
        bool is_float = false;
        if (i < s.size() && s[i] == '.') {
            is_float = true;
            ++i;
            if (i >= s.size() || !isDigit(s[i])) throw std::runtime_error("json: invalid number");
            while (i < s.size() && isDigit(s[i])) ++i;
        }
        if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
            is_float = true;
            ++i;
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
            if (i >= s.size() || !isDigit(s[i])) throw std::runtime_error("json: invalid number");
            while (i < s.size() && isDigit(s[i])) ++i;
        }
        std::string num = s.substr(start, i - start);
        if (is_float) {
            char* end = nullptr;
            errno = 0;
            double v = std::strtod(num.c_str(), &end);
            if (!end || *end != '\0' || errno == ERANGE || !std::isfinite(v))
                throw std::runtime_error("json: number out of range");
            return json(v);
        }
        char* end = nullptr;
        errno = 0;
        long long v = std::strtoll(num.c_str(), &end, 10);
        if (!end || *end != '\0' || errno == ERANGE)
            throw std::runtime_error("json: integer out of range");
        return json(static_cast<int64_t>(v));
    }
};

inline json json::parse(const std::string& text) {
    size_t i = 0;
    // 容错：跳过 UTF-8 BOM（部分 Windows 程序写入教材/接口响应时可能带 BOM）。
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        i = 3;
    }
    json result = parse_value(text, i, 0);
    skip_ws(text, i);
    if (i != text.size()) throw std::runtime_error("json: trailing characters");
    return result;
}

} // namespace nlohmann
