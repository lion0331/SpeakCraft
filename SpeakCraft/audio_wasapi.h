#pragma once
#include <windows.h>

#include <cstdint>
#include <memory>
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
    struct SharedState;
    struct ThreadContext;
    static unsigned __stdcall ThreadProc(LPVOID param);
    static void Run(const std::shared_ptr<SharedState>& state);
    static void BuildWav(const std::vector<uint8_t>& pcm, SharedState& state);
    static void SetError(SharedState& state, const std::wstring& error);

    HANDLE m_thread = nullptr;
    // 线程只持有 SharedState 的引用，不再访问 WasapiRecorder 对象本身；
    // 即使极端情况下析构走了 TerminateThread 兜底，也不会出现线程访问已析构 this 的释放后使用。
    std::shared_ptr<SharedState> m_state;
    // 仅用于 m_state 尚未创建成功时的初始化错误，避免共享状态分配失败后 LastError 为空。
    std::wstring m_initError;
};