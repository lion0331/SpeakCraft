#include "eval_api.h"

#include <windows.h>
#include <rpc.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <random>
#include <vector>
#include <sstream>

#include "base64.h"
#include "http_winhttp.h"
#include "json.hpp"

#pragma comment(lib, "rpcrt4.lib")

namespace
{
    // ============================================================================
    // 字符串编码转换（修复：nlohmann/json 不含 wide_to_utf8 / utf8_to_wide）
    // ============================================================================
    namespace strconv
    {
        inline std::string WideToUtf8(const std::wstring& w)
        {
            if (w.empty()) return {};
            int len = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            std::string out(len, '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        inline std::wstring Utf8ToWide(const std::string& s)
        {
            if (s.empty()) return {};
            int len = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                static_cast<int>(s.size()), nullptr, 0);
            if (len <= 0) return {};
            std::wstring out(len, L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                static_cast<int>(s.size()), out.data(), len);
            return out;
        }
    }

    // ============================================================================
    // 纯 C++ SHA-256 / HMAC-SHA256（不依赖系统加密库，行为确定、便于验证）
    // ============================================================================

    uint32_t RotR32(uint32_t x, uint32_t n)
    {
        return (x >> n) | (x << (32 - n));
    }

    struct Sha256
    {
        uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
        uint64_t bitlen = 0;
        uint8_t buf[64] = {};
        size_t buflen = 0;

        static constexpr uint32_t K[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
            0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
            0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
            0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
            0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
            0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
            0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
            0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
            0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

        void Transform(const uint8_t* p)
        {
            uint32_t w[64];
            for (int i = 0; i < 16; ++i)
            {
                w[i] = (static_cast<uint32_t>(p[i * 4]) << 24) |
                    (static_cast<uint32_t>(p[i * 4 + 1]) << 16) |
                    (static_cast<uint32_t>(p[i * 4 + 2]) << 8) |
                    static_cast<uint32_t>(p[i * 4 + 3]);
            }
            for (int i = 16; i < 64; ++i)
            {
                uint32_t s0 = RotR32(w[i - 15], 7) ^ RotR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
                uint32_t s1 = RotR32(w[i - 2], 17) ^ RotR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
                w[i] = w[i - 16] + s0 + w[i - 7] + s1;
            }

            uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
            uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];

            for (int i = 0; i < 64; ++i)
            {
                uint32_t S1 = RotR32(e, 6) ^ RotR32(e, 11) ^ RotR32(e, 25);
                uint32_t ch = (e & f) ^ (~e & g);
                uint32_t temp1 = hh + S1 + ch + K[i] + w[i];
                uint32_t S0 = RotR32(a, 2) ^ RotR32(a, 13) ^ RotR32(a, 22);
                uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
                uint32_t temp2 = S0 + maj;

                hh = g;
                g = f;
                f = e;
                e = d + temp1;
                d = c;
                c = b;
                b = a;
                a = temp1 + temp2;
            }

            h[0] += a; h[1] += b; h[2] += c; h[3] += d;
            h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
        }

        void Update(const uint8_t* data, size_t len)
        {
            for (size_t i = 0; i < len; ++i)
            {
                buf[buflen++] = data[i];
                bitlen += 8;
                if (buflen == 64)
                {
                    Transform(buf);
                    buflen = 0;
                }
            }
        }

        void Final(uint8_t digest[32])
        {
            const uint64_t totalBits = bitlen;

            uint8_t one = 0x80;
            Update(&one, 1);
            uint8_t zero = 0x00;
            while (buflen != 56) Update(&zero, 1);

            uint8_t lenBytes[8] = {};
            for (int i = 0; i < 8; ++i)
            {
                lenBytes[i] = static_cast<uint8_t>((totalBits >> (56 - i * 8)) & 0xFF);
            }
            Update(lenBytes, 8);

            for (int i = 0; i < 8; ++i)
            {
                digest[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xFF);
                digest[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFF);
                digest[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFF);
                digest[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFF);
            }
        }
    };

    std::string ToLowerHex(const uint8_t* data, size_t len)
    {
        static const char* hex = "0123456789abcdef";
        std::string out;
        out.reserve(len * 2);
        for (size_t i = 0; i < len; ++i)
        {
            out += hex[data[i] >> 4];
            out += hex[data[i] & 0xF];
        }
        return out;
    }

    std::string Sha256Hex(const std::string& data)
    {
        Sha256 ctx;
        ctx.Update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        uint8_t digest[32] = {};
        ctx.Final(digest);
        return ToLowerHex(digest, 32);
    }

    std::string HmacSha256Hex(const std::string& key, const std::string& data)
    {
        uint8_t keyBlock[64] = {};

        if (key.size() > 64)
        {
            Sha256 ctx;
            ctx.Update(reinterpret_cast<const uint8_t*>(key.data()), key.size());
            uint8_t d[32] = {};
            ctx.Final(d);
            std::memcpy(keyBlock, d, 32);
        }
        else
        {
            std::memcpy(keyBlock, key.data(), key.size());
        }

        uint8_t ipad[64] = {}, opad[64] = {};
        for (int i = 0; i < 64; ++i)
        {
            ipad[i] = keyBlock[i] ^ 0x36;
            opad[i] = keyBlock[i] ^ 0x5C;
        }

        Sha256 inner;
        inner.Update(ipad, 64);
        inner.Update(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        uint8_t innerDigest[32] = {};
        inner.Final(innerDigest);

        Sha256 outer;
        outer.Update(opad, 64);
        outer.Update(innerDigest, 32);
        uint8_t outerDigest[32] = {};
        outer.Final(outerDigest);

        return ToLowerHex(outerDigest, 32);
    }

    // ---- 通用小工具 ------------------------------------------------------------

    std::wstring ToLowerWide(std::wstring s)
    {
        for (auto& c : s) c = static_cast<wchar_t>(::towlower(c));
        return s;
    }

    std::string StripScheme(const std::wstring& endpoint)
    {
        std::wstring host = endpoint;
        size_t pos = host.find(L"://");
        if (pos != std::wstring::npos) host = host.substr(pos + 3);
        pos = host.find(L'/');
        if (pos != std::wstring::npos) host = host.substr(0, pos);
        return strconv::WideToUtf8(host);
    }

    std::string LowerAscii(std::string s)
    {
        for (auto& c : s) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    std::string HttpBodyPreview(const std::string& body, size_t maxLen)
    {
        if (body.size() <= maxLen) return body;
        return body.substr(0, maxLen) + "...";
    }

    // 修复：移除每次调用的 srand，改用 random_device 保证兜底 UUID 不重复
    std::string GenerateUuid()
    {
        UUID uuid = {};
        if (::UuidCreate(&uuid) == RPC_S_OK)
        {
            RPC_CSTR str = nullptr;
            if (::UuidToStringA(&uuid, &str) == RPC_S_OK && str)
            {
                std::string s(reinterpret_cast<const char*>(str));
                ::RpcStringFreeA(&str);
                return s;
            }
        }
        // 兜底：random_device + 时间戳 + PID，避免同毫秒重复
        std::random_device rd;
        char buf[80] = {};
        std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx",
            rd(),
            rd() & 0xFFFF,
            rd() & 0xFFFF,
            rd() & 0xFFFF,
            (static_cast<unsigned long long>(time(nullptr)) << 32) |
            static_cast<unsigned long long>(::GetCurrentProcessId()));
        return buf;
    }

    // ============================================================================
    // 腾讯智聆口语评测（SOEN）实现
    // 腾讯云 V3 签名：每个请求带 Authorization 头，不在 Body/URL 中裸传密钥。
    // 音频在内存中完成 base64，作为 UserVoiceData 上传，不写磁盘。
    // ============================================================================

    EvalResult EvaluateTencent(const EvalConfig& cfg,
        const std::wstring& refText,
        const std::vector<uint8_t>& wavData)
    {
        EvalResult result;

        const std::string service = "soe";
        const std::string action = "TransmitOralProcessWithInit";
        const std::string actionLower = LowerAscii(action);
        const std::string host = LowerAscii(StripScheme(cfg.endpoint));
        const std::string secretId = strconv::WideToUtf8(cfg.secretId);
        const std::string secretKey = strconv::WideToUtf8(cfg.secretKey);
        const std::string version = strconv::WideToUtf8(cfg.version);

        if (secretId.empty() || secretKey.empty())
        {
            result.error = L"口语评测 SecretId/SecretKey 未配置，请到\"设置\"中填写";
            return result;
        }
        if (host.empty())
        {
            result.error = L"口语评测接口地址为空，请到\"设置\"中填写";
            return result;
        }

        // 1. 组装请求体（内存 WAV -> base64 -> UserVoiceData，不写磁盘）
        time_t now = time(nullptr);
        struct tm utc = {};
        gmtime_s(&utc, &now);
        char dateBuf[16] = {};
        std::snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d",
            utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday);
        const std::string date = dateBuf;
        const std::string timestamp = std::to_string(static_cast<long long>(now));

        // 每次请求生成 UUID，避免请求冲突
        const std::string sessionId = GenerateUuid();
        const std::string userVoiceData = base64::encode(std::string(
            reinterpret_cast<const char*>(wavData.data()), wavData.size()));

        nlohmann::json reqBody;
        reqBody["SeqId"] = 1;
        reqBody["IsEnd"] = 1;
        reqBody["VoiceFileType"] = 2;          // WAV文件填2
        reqBody["VoiceEncodeType"] = 1;
        reqBody["UserVoiceData"] = userVoiceData;
        reqBody["SessionId"] = sessionId;
        reqBody["RefText"] = strconv::WideToUtf8(refText);
        reqBody["EvalMode"] = cfg.evalMode;
        reqBody["ScoreCoeff"] = 1.0;           // 修复：API 要求 float，用 1.0 而非 1
        reqBody["ServerEngineType"] = cfg.serverEngineType;

        // ========== 直接手写JSON字符串，绕开所有序列化API缺失 ==========
        std::string refTextUtf8 = strconv::WideToUtf8(refText);
        std::string body = "{"
            "\"SeqId\":1,"
            "\"IsEnd\":1,"
            "\"VoiceFileType\":2,"
            "\"VoiceEncodeType\":1,"
            "\"UserVoiceData\":\"" + userVoiceData + "\","
            "\"SessionId\":\"" + sessionId + "\","
            "\"RefText\":\"" + refTextUtf8 + "\","
            "\"EvalMode\":" + std::to_string(cfg.evalMode) + ","
            "\"ScoreCoeff\":1.0,"
            "\"ServerEngineType\":" + std::to_string(cfg.serverEngineType) +
            "}";

        // 2. TC3-HMAC-SHA256 签名（腾讯云 V3 规范）
        const std::string payloadHash = Sha256Hex(body);

        const std::string canonicalHeaders =
            "content-type:application/json; charset=utf-8\n"
            "host:" + host + "\n"
            "x-tc-action:" + actionLower + "\n";
        const std::string signedHeaders = "content-type;host;x-tc-action";

        const std::string canonicalRequest =
            "POST\n"
            "/\n"
            "\n"
            + canonicalHeaders
            + signedHeaders +
            "\n"
            + payloadHash;

        const std::string credentialScope = date + "/" + service + "/tc3_request";
        const std::string stringToSign =
            "TC3-HMAC-SHA256\n" +
            timestamp + "\n" +
            credentialScope + "\n" +
            Sha256Hex(canonicalRequest);

        const std::string secretDate = HmacSha256Hex("TC3" + secretKey, date);
        const std::string secretService = HmacSha256Hex(secretDate, service);
        const std::string secretSigning = HmacSha256Hex(secretService, "tc3_request");
        const std::string signature = HmacSha256Hex(secretSigning, stringToSign);

        const std::string authorization =
            "TC3-HMAC-SHA256 Credential=" + secretId + "/" + credentialScope +
            ", SignedHeaders=" + signedHeaders + ", Signature=" + signature;

        // 3. 发送请求
        std::wstring url = cfg.endpoint;
        if (url.find(L"://") == std::wstring::npos)
        {
            url = L"https://" + url;
        }

        std::vector<std::pair<std::string, std::string>> headers;
        headers.emplace_back("Content-Type", "application/json; charset=utf-8");
        // 注意：若 HttpPost 内部已由 WinHTTP 自动设置 Host，此行可能导致重复 Host 头。
        // 若服务端返回 400 Bad Request，请移除此行并依赖 WinHTTP 自动生成。
        headers.emplace_back("Host", host);
        headers.emplace_back("X-TC-Action", action);
        headers.emplace_back("X-TC-Version", version);
        headers.emplace_back("X-TC-Timestamp", timestamp);
        headers.emplace_back("X-TC-Region", strconv::WideToUtf8(cfg.region));
        headers.emplace_back("Authorization", authorization);


        HttpResponse http = HttpPost(url, headers, body, cfg.timeoutMs);
        if (!http.ok)
        {
            result.error = L"口语评测网络请求失败: " + http.error;
            return result;
        }
        if (http.status != 200)
        {
            result.error = L"口语评测 HTTP " + std::to_wstring(http.status) + L"\n" +
                strconv::Utf8ToWide(HttpBodyPreview(http.body, 500));
            return result;
        }

        // 4. 解析返回 JSON：总分/准确度/流利度/完整度/逐词对错
        try
        {
            nlohmann::json root = nlohmann::json::parse(http.body);

            // 修复：先校验 Response 字段存在且为对象，避免 root["Response"] 抛异常
            if (!root.is_object() || !root.contains("Response") ||
                !root["Response"].is_object())
            {
                result.error = L"口语评测响应格式异常（缺少 Response 字段）: " +
                    strconv::Utf8ToWide(HttpBodyPreview(http.body, 300));
                return result;
            }

            const nlohmann::json& resp = root["Response"];
            if (resp.contains("Error"))
            {
                const nlohmann::json& e = resp["Error"];
                const std::wstring code = strconv::Utf8ToWide(e.value<std::string>("Code", ""));
                const std::wstring message = strconv::Utf8ToWide(e.value<std::string>("Message", ""));

                result.error = L"口语评测接口错误 [" + code + L"] " + message;

                if (code == L"AuthFailure.SignatureFailure" ||
                    code == L"AuthFailure.SecretIdNotFound" ||
                    code == L"AuthFailure.InvalidSecretId")
                {
                    result.error += L"\n\n排查建议：\n"
                        L"1.请核对 SecretId / SecretKey 是否填写正确，无空格换行；\n"
                        L"2.本机系统UTC时间与网络时间误差≤5分钟；\n"
                        L"3.密钥已开通智聆口语评测(SOEN新版)；\n"
                        L"4.子账号需要授予SOE权限；\n"
                        L"5.host、version、请求参数与SOEN文档保持一致。";
                }
                return result;
            }

            result.success = true;
            result.rawJson = http.body;
            result.accuracy = resp.value<double>("PronAccuracy", 0.0);
            result.fluency = resp.value<double>("PronFluency", 0.0);
            result.completeness = resp.value<double>("PronCompletion", 0.0);
            result.totalScore = resp.value<double>("SuggestedScore", 0.0);
            if (result.totalScore <= 0.0) result.totalScore = result.accuracy;

            // 逐词打分 / 错读漏读数组
            if (resp.contains("Words") && resp["Words"].is_array())
            {
                const nlohmann::json& words = resp["Words"];
                for (size_t i = 0; i < words.size(); ++i)
                {
                    const nlohmann::json& w = words[i];
                    EvalWord ew;
                    ew.word = strconv::Utf8ToWide(w.value<std::string>("Word", ""));
                    ew.accuracy = w.value<double>("PronAccuracy", 0.0);
                    ew.fluency = w.value<double>("PronFluency", 0.0);
                    ew.matchTag = w.value<int>("MatchTag", -1);
                    result.words.push_back(std::move(ew));
                }
            }
        }
        catch (const std::exception& ex)
        {
            result.error = L"口语评测响应解析失败: " + strconv::Utf8ToWide(ex.what());
        }
        return result;
    }

    // ============================================================================
    // 口语评测统一入口：读取 cfg.provider，按服务商分派。
    // ============================================================================
}
    EvalResult EvaluateSpeech(const EvalConfig& cfg,
        const std::wstring& refText,
        const std::vector<uint8_t>& wavData)
    {
        EvalResult result;
        if (refText.empty())
        {
            result.error = L"标准句为空，无法评测";
            return result;
        }
        if (wavData.size() <= 44)
        {
            result.error = L"录音数据为空或过短";
            return result;
        }

        const std::wstring provider = ToLowerWide(cfg.provider);

        // 与EvalConfig默认provider tencent_soen对齐
        if (provider == L"tencent_soen")
        {
            return EvaluateTencent(cfg, refText, wavData);
        }

        result.error = L"暂不支持评测服务商: " + cfg.provider +
            L"\n\n当前内置：tencent_soen（腾讯智聆SOEN新版）。\n"
            L"如需接入其他服务商，请在设置中确认 provider 名称，"
            L"并在 eval_api.cpp 中添加对应实现。";
        return result;
    }

