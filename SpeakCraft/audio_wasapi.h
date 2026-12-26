#pragma once
#include <windows.h>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// WASAPI 后台录音：强制输出 16000Hz / 16bit / 单声道 PCM-WAV。
// 全程内存录音，不写磁盘。Start 后由内部线程采集，Stop 通知停止。
class WasapiRecorder {
public:
    WasapiRecorder() = default;
    ~WasapiRecorder();

    WasapiRecorder(const WasapiRecorder&) = delete;
    WasapiRecorder& operator=(const WasapiRecorder&) = delete;

    // 开始录音，maxSeconds 为最长录制秒数（防止超长计费）。
    bool Start(int maxSeconds);

    // 请求停止（线程会在数毫秒内结束采集）。
    void Stop();

    bool IsRecording() const;

    // 等待采集线程结束并生成 WAV。
    bool WaitUntilFinished(DWORD timeoutMs);

    // 线程安全地获取录音数据副本 / 最近错误副本。
    std::vector<uint8_t> WavData() const;
    std::wstring LastError() const;

private:
    static unsigned __stdcall ThreadProc(LPVOID param);
    void Run();
    void BuildWav(const std::vector<uint8_t>& pcm);
    void SetError(const std::wstring& error);

    HANDLE m_thread = nullptr;
    HANDLE m_stopEvent = nullptr;   // 手动重置事件：停止信号一旦置位保持有效
    LONG m_recording = 0;
    int m_maxSeconds = 15;
    mutable std::mutex m_mutex;     // 保护 m_wav / m_error
    std::vector<uint8_t> m_wav;
    std::wstring m_error;
};