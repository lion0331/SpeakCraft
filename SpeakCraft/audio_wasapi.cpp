#include "audio_wasapi.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <process.h>

#include <cstring>
#include <utility>

#pragma comment(lib, "ole32.lib")

namespace {
constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kBitsPerSample = 16;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBlockAlign = kChannels * kBitsPerSample / 8;   // 2
constexpr uint32_t kByteRate = kSampleRate * kBlockAlign;          // 32000
constexpr REFERENCE_TIME kBufferDuration = 10000000;               // 1 秒缓冲

template <typename T>
struct ComReleaseGuard {
    T*& ptr;
    ~ComReleaseGuard() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
};

struct RawHandleGuard {
    HANDLE& handle;
    ~RawHandleGuard() {
        if (handle) {
            ::CloseHandle(handle);
            handle = nullptr;
        }
    }
};

struct CoUninitGuard {
    bool active = false;
    ~CoUninitGuard() {
        if (active) ::CoUninitialize();
    }
};
} // namespace

WasapiRecorder::~WasapiRecorder() {
    Stop();
    // 等待录音线程退出；正常最多几十毫秒。若驱动卡死超过 15 秒，最后兜底结束线程，
    // 绝不能像旧代码那样超时后直接 CloseHandle 并析构成员，否则线程继续访问 this 会造成释放后使用。
    if (m_thread) {
        if (::WaitForSingleObject(m_thread, 15000) != WAIT_OBJECT_0) {
            ::TerminateThread(m_thread, 1);
            ::WaitForSingleObject(m_thread, 2000);
        }
        ::CloseHandle(m_thread);
        m_thread = nullptr;
    }
    if (m_stopEvent) {
        ::CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
}

bool WasapiRecorder::Start(int maxSeconds) {
    if (IsRecording()) return false;
    if (maxSeconds <= 0) maxSeconds = 15;
    if (maxSeconds > 15) maxSeconds = 15; // 单句录音时长限制：最大 15 秒

    // 上一次录音线程可能刚写完数据但还没完全退出；最多等 1 秒回收，绝不关闭仍在运行的线程句柄。
    if (m_thread) {
        DWORD wait = ::WaitForSingleObject(m_thread, 1000);
        if (wait != WAIT_OBJECT_0) {
            SetError(L"上一次录音线程仍在收尾，请稍后重试");
            return false;
        }
        ::CloseHandle(m_thread);
        m_thread = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_error.clear();
        m_wav.clear();
    }
    m_maxSeconds = maxSeconds;

    if (!m_stopEvent) {
        // 手动重置事件：Stop() 置位后保持信号，避免线程错过停止请求
        m_stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_stopEvent) {
            SetError(L"创建录音停止事件失败");
            return false;
        }
    }
    ::ResetEvent(m_stopEvent);

    ::InterlockedExchange(&m_recording, 1);
    m_thread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, ThreadProc, this, 0, nullptr));
    if (!m_thread) {
        ::InterlockedExchange(&m_recording, 0);
        SetError(L"创建录音线程失败");
        return false;
    }
    return true;
}

void WasapiRecorder::Stop() {
    if (m_stopEvent) ::SetEvent(m_stopEvent);
}

bool WasapiRecorder::IsRecording() const {
    return ::InterlockedCompareExchange(const_cast<LONG*>(&m_recording), 0, 0) != 0;
}

bool WasapiRecorder::WaitUntilFinished(DWORD timeoutMs) {
    if (!m_thread) return true;
    DWORD r = ::WaitForSingleObject(m_thread, timeoutMs);
    if (r == WAIT_OBJECT_0) {
        ::CloseHandle(m_thread);
        m_thread = nullptr;
        return true;
    }
    return false;
}

std::vector<uint8_t> WasapiRecorder::WavData() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_wav;
}

std::wstring WasapiRecorder::LastError() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_error;
}

void WasapiRecorder::SetError(const std::wstring& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_error = error;
}

unsigned __stdcall WasapiRecorder::ThreadProc(LPVOID param) {
    auto* self = static_cast<WasapiRecorder*>(param);
    try {
        self->Run();
    } catch (...) {
        // 捕获线程内分配异常等，避免 std::terminate 结束整个进程；COM 指针由 Run 内 RAII 释放。
        try {
            self->SetError(L"录音过程发生内部异常（内存不足或设备异常），本次录音作废。");
        } catch (...) {}
        ::InterlockedExchange(&self->m_recording, 0);
    }
    return 0;
}

void WasapiRecorder::Run() {
    const HRESULT hrCom = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comInited = SUCCEEDED(hrCom);
    CoUninitGuard comGuard{comInited};
    if (FAILED(hrCom)) {
        wchar_t buf[128] = {};
        _snwprintf_s(buf, _TRUNCATE,
                     L"初始化录音组件失败（错误码 0x%08lX）。", static_cast<unsigned long>(hrCom));
        SetError(buf);
        ::InterlockedExchange(&m_recording, 0);
        return;
    }

    IMMDeviceEnumerator* pEnumerator = nullptr;
    IMMDevice* pDevice = nullptr;
    IAudioClient* pAudioClient = nullptr;
    IAudioCaptureClient* pCapture = nullptr;
    ComReleaseGuard<IMMDeviceEnumerator> enumeratorGuard{pEnumerator};
    ComReleaseGuard<IMMDevice> deviceGuard{pDevice};
    ComReleaseGuard<IAudioClient> audioClientGuard{pAudioClient};
    ComReleaseGuard<IAudioCaptureClient> captureGuard{pCapture};
    HANDLE hEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr); // 自动重置：音频数据到达事件
    RawHandleGuard eventGuard{hEvent};
    std::vector<uint8_t> pcm;
    bool useEvent = true;

    do {
        if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), (void**)&pEnumerator))) {
            SetError(L"无法创建音频设备枚举器（MMDeviceEnumerator）");
            break;
        }

        // 优先使用控制台默认麦克风，失败时回退到通信默认设备
        HRESULT hrEndpoint = pEnumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &pDevice);
        if (FAILED(hrEndpoint)) {
            hrEndpoint = pEnumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &pDevice);
        }
        if (FAILED(hrEndpoint)) {
            SetError(L"未找到可用的录音设备（麦克风）。\n"
                     L"请检查麦克风是否已连接，并在 Windows“隐私和安全性 → 麦克风”中允许应用访问麦克风。");
            break;
        }

        if (FAILED(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     (void**)&pAudioClient))) {
            SetError(L"无法激活音频客户端");
            break;
        }

        WAVEFORMATEX wf = {};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = kChannels;
        wf.nSamplesPerSec = kSampleRate;
        wf.wBitsPerSample = kBitsPerSample;
        wf.nBlockAlign = kBlockAlign;
        wf.nAvgBytesPerSec = kByteRate;
        wf.cbSize = 0;

        // 共享模式默认只接受设备混音格式（常见为 48kHz/立体声）。
        // 必须加 AUTOCONVERTPCM，由音频引擎自动重采样为 16k/16bit/单声道；
        // 否则在普通设备上 Initialize 会直接返回 AUDCLNT_E_UNSUPPORTED_FORMAT。
        const DWORD convertFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                   AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

        // 先尝试事件驱动（低延迟），失败则回退到轮询模式，提高兼容性。
        HRESULT hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                              convertFlags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                              kBufferDuration,
                                              0,
                                              &wf,
                                              nullptr);
        useEvent = SUCCEEDED(hr);
        if (FAILED(hr)) {
            hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                          convertFlags,
                                          kBufferDuration,
                                          0,
                                          &wf,
                                          nullptr);
            if (FAILED(hr)) {
                wchar_t buf[256] = {};
                _snwprintf_s(buf, _TRUNCATE,
                             L"麦克风初始化失败（错误码 0x%08lX）。\n"
                             L"请确认麦克风未被其他程序独占、已在系统隐私设置中允许访问，或更换录音设备。",
                             static_cast<unsigned long>(hr));
                SetError(buf);
                break;
            }
        }

        if (useEvent) {
            if (!hEvent || FAILED(pAudioClient->SetEventHandle(hEvent))) {
                // 事件模式失败时退回轮询模式，而不是直接报错。
                pAudioClient->Release();
                pAudioClient = nullptr;
                if (FAILED(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                             (void**)&pAudioClient))) {
                    SetError(L"无法激活音频客户端");
                    break;
                }
                hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                              convertFlags,
                                              kBufferDuration,
                                              0,
                                              &wf,
                                              nullptr);
                if (FAILED(hr)) {
                    wchar_t buf[256] = {};
                    _snwprintf_s(buf, _TRUNCATE,
                                 L"麦克风初始化失败（错误码 0x%08lX）。", static_cast<unsigned long>(hr));
                    SetError(buf);
                    break;
                }
                useEvent = false;
            }
        }
        if (FAILED(pAudioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&pCapture))) {
            SetError(L"获取音频采集客户端失败");
            break;
        }
        const ULONGLONG deadline = ::GetTickCount64() +
            static_cast<ULONGLONG>(m_maxSeconds) * 1000ull;
        const size_t maxPcmBytes = static_cast<size_t>(kByteRate) * static_cast<size_t>(m_maxSeconds);
        // 先把缓冲预留在 Start 之前，避免音频流已启动后因分配异常退出导致状态不一致。
        pcm.reserve(maxPcmBytes);
        if (FAILED(pAudioClient->Start())) {
            SetError(L"启动录音失败，请确认麦克风未被其他程序独占占用");
            break;
        }

        bool captureOk = true;
        // 采集循环：任何一次迭代都会检查停止事件，保证 Stop() 能立即生效
        while (true) {
            if (::WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0) break;
            if (::GetTickCount64() >= deadline) break;
            if (pcm.size() >= maxPcmBytes) break;

            if (useEvent) {
                // 等待音频数据到达，最多 100ms（超时后回到循环顶检查停止信号）
                ::WaitForSingleObject(hEvent, 100);
            } else {
                ::Sleep(50);
            }

            // 排空当前就绪的音频包；内层同样检查停止事件、deadline 与最大 PCM 上限，避免死循环或无限扩容。
            for (;;) {
                if (::WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0) break;
                if (::GetTickCount64() >= deadline) break;
                if (pcm.size() >= maxPcmBytes) break;

                UINT32 packetFrames = 0;
                HRESULT hrNext = pCapture->GetNextPacketSize(&packetFrames);
                if (FAILED(hrNext)) {
                    // 设备被拔出或被系统收回时，及时退出而不是空转到 15 秒。
                    captureOk = false;
                    break;
                }
                if (packetFrames == 0) break;

                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                HRESULT hrGet = pCapture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hrGet)) {
                    captureOk = false;
                    break;
                }
                if (frames == 0) {
                    // 防御：未取到帧时释放空包并退出内层循环，避免死循环
                    pCapture->ReleaseBuffer(0);
                    break;
                }

                size_t sampleBytes = static_cast<size_t>(frames) * kBlockAlign;
                const size_t room = maxPcmBytes - pcm.size();
                if (sampleBytes > room) sampleBytes = room;
                if (sampleBytes > 0) {
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || data == nullptr) {
                        // 静音包 pData 内容可能是无效数据，必须主动写零。
                        pcm.insert(pcm.end(), sampleBytes, 0);
                    } else {
                        pcm.insert(pcm.end(), data, data + sampleBytes);
                    }
                }
                pCapture->ReleaseBuffer(frames);
            }
            if (!captureOk) break;
        }

        pAudioClient->Stop();
        if (!captureOk) {
            // 设备中途断开/被收回时，即使已经采到一部分数据也明确报错，避免把半截录音送去评测。
            SetError(L"录音过程中音频设备异常（可能已断开或被其他程序占用），本次录音作废。");
        }
    } while (false);

    // COM 指针、事件句柄与 COM 初始化由 RAII 在函数返回/异常展开时释放。
    BuildWav(pcm);
    ::InterlockedExchange(&m_recording, 0);
}

void WasapiRecorder::BuildWav(const std::vector<uint8_t>& pcm) {
    uint32_t dataSize = static_cast<uint32_t>(pcm.size());
    std::vector<uint8_t> wav(44 + dataSize);

    auto put16 = [&wav](size_t off, uint16_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    auto put32 = [&wav](size_t off, uint32_t v) {
        wav[off] = static_cast<uint8_t>(v & 0xFF);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };

    std::memcpy(&wav[0], "RIFF", 4);
    put32(4, 36 + dataSize);
    std::memcpy(&wav[8], "WAVE", 4);
    std::memcpy(&wav[12], "fmt ", 4);
    put32(16, 16);                       // fmt chunk size
    put16(20, 1);                        // PCM
    put16(22, kChannels);
    put32(24, kSampleRate);
    put32(28, kByteRate);
    put16(32, kBlockAlign);
    put16(34, kBitsPerSample);
    std::memcpy(&wav[36], "data", 4);
    put32(40, dataSize);
    if (dataSize > 0) {
        std::memcpy(&wav[44], pcm.data(), dataSize);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_wav = std::move(wav);
    }
}