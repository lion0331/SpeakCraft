#include "eval_api.h"
#include "config_ini.h"

#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <string>
#include <vector>
#include <sstream>
#include <iomanip>
#include <map>
#include <random>
#include <chrono>
#include <fstream>
#include "json.hpp"

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")

namespace
{
    std::string WideToUtf8(const std::wstring& wstr)
    {
        if (wstr.empty()) return "";
        int sz = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), nullptr, 0, nullptr, nullptr);
        std::string res(sz, 0);
        WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), (int)wstr.size(), &res[0], sz, nullptr, nullptr);
        return res;
    }

    std::wstring Utf8ToWide(const std::string& u8)
    {
        if (u8.empty()) return L"";
        int sz = MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), nullptr, 0);
        std::wstring res(sz, 0);
        MultiByteToWideChar(CP_UTF8, 0, u8.c_str(), (int)u8.size(), &res[0], sz);
        return res;
    }

    std::string UrlEncode(const std::string& s)
    {
        std::ostringstream oss;
        oss << std::hex << std::uppercase;
        for (size_t i = 0; i < s.size(); ++i)
        {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
            {
                oss << static_cast<char>(c);
            }
            else
            {
                oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
            }
        }
        return oss.str();
    }

    std::string GenerateUuid()
    {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<uint32_t> dist;
        char buf[64];
        std::snprintf(buf, sizeof(buf),
            "%08x-%04x-%04x-%04x-%012llx",
            dist(gen),
            dist(gen) & 0xFFFF,
            dist(gen) & 0xFFFF,
            dist(gen) & 0xFFFF,
            (unsigned long long)dist(gen) << 32 | dist(gen));
        return std::string(buf);
    }

    // BCrypt HMAC‑SHA1
    bool BcryptHmacSha1(const std::string& key, const std::string& data, std::vector<uint8_t>& outHash)
    {
        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        ULONG hashObjLen = 0;
        std::vector<uint8_t> hashObjBuf;
        const ULONG hashOutLen = 20;
        outHash.resize(hashOutLen);

        if (BCryptOpenAlgorithmProvider(&hAlg, L"SHA1", nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
            return false;

        BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&hashObjLen, sizeof(hashObjLen), nullptr, 0);
        hashObjBuf.resize(hashObjLen);

        if (BCryptCreateHash(hAlg, &hHash, hashObjBuf.data(), hashObjLen,
            reinterpret_cast<PUCHAR>(const_cast<char*>(key.data())), (ULONG)key.size(), 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }
        BCryptHashData(hHash, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), (ULONG)data.size(), 0);
        BCryptFinishHash(hHash, outHash.data(), hashOutLen, 0);

        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return true;
    }

    std::string Base64Encode(const uint8_t* data, size_t len)
    {
        DWORD outLen = 0;
        CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen);
        std::string res(outLen, 0);
        CryptBinaryToStringA(data, (DWORD)len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, &res[0], &outLen);
        if (!res.empty()) res.pop_back();
        return res;
    }

    std::string HmacSha1Base64(const std::string& key, const std::string& data)
    {
        std::vector<uint8_t> hash;
        if (!BcryptHmacSha1(key, data, hash)) return "";
        return Base64Encode(hash.data(), hash.size());
    }

    using ParamMap = std::map<std::string, std::string>;

    std::string BuildSignSource(const std::string& host, const std::string& path, uint64_t appid, const ParamMap& params)
    {
        std::ostringstream oss;
        oss << host << path << "/" << appid << "?";
        bool first = true;
        for (const auto& p : params)
        {
            if (p.first == "signature") continue;
            if (!first) oss << "&";
            first = false;
            oss << p.first << "=" << p.second;
        }
        return oss.str();
    }

    EvalResult ParseSoenResponse(const nlohmann::json& j)
    {
        EvalResult r;
        int code = j.value<int>("code", -1);
        if (code != 0)
        {
            r.success = false;
            r.error = Utf8ToWide(j.value<std::string>("message", ""));
            return r;
        }
        r.success = true;

        if (j.contains("result") && j["result"].is_object())
        {
            auto& res = j["result"];
            r.accuracy = res.value<double>("PronAccuracy", 0.0);
            r.fluency = res.value<double>("PronFluency", 0.0);
            r.completeness = res.value<double>("PronCompletion", 0.0);
            r.totalScore = res.value<double>("SuggestedScore", 0.0);
            if (r.totalScore <= 0) r.totalScore = r.accuracy;

            if (res.contains("Words") && res["Words"].is_array())
            {
                for (size_t idx = 0; idx < res["Words"].size(); ++idx)
                {
                    auto& wj = res["Words"][idx];
                    EvalWord ew{};
                    ew.word = Utf8ToWide(wj.value<std::string>("Word", ""));
                    ew.accuracy = wj.value<double>("PronAccuracy", 0.0);
                    ew.fluency = wj.value<double>("PronFluency", 0.0);
                    ew.matchTag = wj.value<int>("MatchTag", -1);
                    r.words.push_back(std::move(ew));
                }
            }
        }
        return r;
    }

    // 创建临时wav文件
    bool WriteTempWav(const std::vector<uint8_t>& wavData, std::wstring& outTempPath)
    {
        WCHAR tempPath[MAX_PATH]{};
        GetTempFileNameW(L".", L"soe_", 0, tempPath);
        outTempPath = tempPath;
        std::ofstream ofs(outTempPath, std::ios::binary);
        if (!ofs) return false;
        ofs.write(reinterpret_cast<const char*>(wavData.data()), wavData.size());
        return true;
    }

    // 调用curl，websocket发送二进制，获取输出
    bool CurlWsPost(const std::string& wsUrl, const std::wstring& tempFile, std::string& outStdOutput, int timeoutMs)
    {
        std::wostringstream cmd;
        // curl websocket: --data-binary @文件，关闭进度，输出stdout
        cmd << L"curl -s -N --no-progress-meter -w \"\\n\" ";
        cmd << L"\"" << Utf8ToWide(wsUrl) << L"\" ";
        cmd << L"--data-binary @\"" << tempFile << L"\"";

        STARTUPINFOW si{ sizeof(STARTUPINFOW) };
        PROCESS_INFORMATION pi{};
        si.dwFlags |= STARTF_USESTDHANDLES;

        HANDLE hRead = nullptr, hWrite = nullptr;
        SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
        if (!CreatePipe(&hRead, &hWrite, &sa, 0)) return false;

        si.hStdOutput = hWrite;
        si.hStdError = hWrite;

        std::wstring cmdLine = cmd.str();
        BOOL ok = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);

        CloseHandle(hWrite);

        if (!ok)
        {
            CloseHandle(hRead);
            return false;
        }

        WaitForSingleObject(pi.hProcess, timeoutMs);

        //读取输出
        char buf[4096];
        DWORD rd;
        outStdOutput.clear();
        while (ReadFile(hRead, buf, _countof(buf), &rd, nullptr) && rd > 0)
        {
            outStdOutput.append(buf, rd);
        }

        CloseHandle(hRead);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }

}

EvalResult EvaluateSpeech(const EvalConfig& cfg,
    const std::wstring& appIdStr,
    const std::wstring& refText,
    const std::vector<uint8_t>& wavData)
{
    EvalResult res{};

    // wstring AppId -> unsigned long long
    unsigned long long appId = 0;
    try
    {
        unsigned long long v = std::stoull(std::wstring(appIdStr));
        appId = v;
    }
    catch (...)
    {
        res.error = L"AppId格式错误，必须是数字";
        return res;
    }

    if (wavData.size() <= 44)
    {
        res.error = L"wav音频数据为空或太短";
        return res;
    }
    if (appId == 0)
    {
        res.error = L"AppId不能为空";
        return res;
    }
    if (cfg.secretId.empty() || cfg.secretKey.empty())
    {
        res.error = L"SecretId/SecretKey未配置";
        return res;
    }

    // ----- 下面原有逻辑不变，直接使用 appId 变量 -----
    std::string refTextU8 = WideToUtf8(refText);
    std::string voiceId = GenerateUuid();
    uint64_t ts = (uint64_t)std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    uint64_t expired = ts + 3600;
    uint32_t nonce = (uint32_t)rand();

    ParamMap params;
    params["secretid"] = WideToUtf8(cfg.secretId);
    params["timestamp"] = std::to_string(ts);
    params["expired"] = std::to_string(expired);
    params["nonce"] = std::to_string(nonce);
    // config_ini.h EvalConfig 字段：serverEngineType(int)，转为字符串
    params["server_engine_type"] = std::to_string(cfg.serverEngineType);
    params["voice_id"] = voiceId;
    params["voice_format"] = "1";
    params["eval_mode"] = std::to_string(cfg.evalMode);
    params["score_coeff"] = std::to_string(1.0);
    params["rec_mode"] = "1";
    if (!refTextU8.empty()) params["ref_text"] = refTextU8;

    const std::string host = "soe.cloud.tencent.com";
    const std::string path = "/soe/api";

    std::string signSource = BuildSignSource(host, path, appId, params);
    std::string signatureRaw = HmacSha1Base64(WideToUtf8(cfg.secretKey), signSource);
    params["signature"] = signatureRaw;

    std::ostringstream qs;
    bool first = true;
    for (auto& p : params)
    {
        if (!first) qs << "&";
        first = false;
        qs << p.first << "=" << UrlEncode(p.second);
    }
    std::string wsUrl = "wss://" + host + path + "/" + std::to_string(appId) + "?" + qs.str();

    //写临时文件
    std::wstring tempWavPath;
    if (!WriteTempWav(wavData, tempWavPath))
    {
        res.error = L"创建临时wav文件失败";
        return res;
    }

    std::string curlOutput;
    if (!CurlWsPost(wsUrl, tempWavPath, curlOutput, (DWORD)cfg.timeoutMs))
    {
        res.error = L"curl调用失败";
        DeleteFileW(tempWavPath.c_str());
        return res;
    }
    DeleteFileW(tempWavPath.c_str());

    if (curlOutput.empty())
    {
        res.error = L"curl返回空输出";
        return res;
    }

    res.rawJson = curlOutput;
    try
    {
        auto j = nlohmann::json::parse(curlOutput);
        res = ParseSoenResponse(j);
    }
    catch (...)
    {
        res.success = false;
        res.error = L"JSON解析失败";
    }
    return res;
}
