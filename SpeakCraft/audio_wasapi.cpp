#include "audio_wasapi.h"

#include <audioclient.h>
#include <mmdeviceapi.h>

#include <cstring>

#pragma comment(lib, "ole32.lib")

namespace {
constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kBitsPerSample = 16;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBlockAlign = kChannels * kBitsPerSample / 8;   // 2
constexpr uint32_t kByteRate = kSampleRate * kBlockAlign;          // 32000
} // namespace

WasapiRecorder::~WasapiRecorder() {
    Stop();
    WaitUntilFinished(5000);
    if (m_stopEvent) {
        ::CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
    if (m_thread) {
        ::CloseHandle(m_thread);
        m_thread = nullptr;
    }
}

bool WasapiRecorder::Start(int maxSeconds) {
    if (IsRecording()) return false;
    if (maxSeconds <= 0) maxSeconds = 15;
    if (maxSeconds > 15) maxSeconds = 15; // 单句录音时长限制：最大 15 秒

    m_error.clear();
    m_wav.clear();
    m_maxSeconds = maxSeconds;

    if (!m_stopEvent) {
        // 手动重置事件：Stop() 置位后保持信号，避免线程错过停止请求
        m_stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_stopEvent) {
            m_error = L"创建录音停止事件失败";
            return false;
        }
    }
    ::ResetEvent(m_stopEvent);

    ::InterlockedExchange(&m_recording, 1);
    m_thread = ::CreateThread(nullptr, 0, ThreadProc, this, 0, nullptr);
    if (!m_thread) {
        ::InterlockedExchange(&m_recording, 0);
        m_error = L"创建录音线程失败";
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

DWORD WINAPI WasapiRecorder::ThreadProc(LPVOID param) {
    auto* self = static_cast<WasapiRecorder*>(param);
    self->Run();
    return 0;
}

void WasapiRecorder::Run() {
    ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMMDeviceEnumerator* pEnumerator = nullptr;
    IMMDevice* pDevice = nullptr;
    IAudioClient* pAudioClient = nullptr;
    IAudioCaptureClient* pCapture = nullptr;
    HANDLE hEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr); // 自动重置：音频数据到达事件
    std::vector<uint8_t> pcm;
    bool useEvent = true;

    do {
        if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), (void**)&pEnumerator))) {
            m_error = L"无法创建音频设备枚举器（MMDeviceEnumerator）";
            break;
        }

        // 优先使用控制台默认麦克风，失败时回退到通信默认设备
        HRESULT hrEndpoint = pEnumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &pDevice);
        if (FAILED(hrEndpoint)) {
            hrEndpoint = pEnumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &pDevice);
        }
        if (FAILED(hrEndpoint)) {
            m_error = L"未找到可用的录音设备（麦克风）。\n"
                      L"请检查麦克风是否已连接，并在 Windows“隐私和安全性 → 麦克风”中允许应用访问麦克风。";
            break;
        }

        if (FAILED(pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     (void**)&pAudioClient))) {
            m_error = L"无法激活音频客户端";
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

        // 先尝试事件驱动（低延迟），失败则回退到轮询模式，提高兼容性。
        // 共享模式下 WASAPI 会自动把设备采样率重采样为 16k/16bit/单声道。
        HRESULT hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                              AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                              10000000, // 1 秒缓冲
                                              0,
                                              &wf,
                                              nullptr);
        useEvent = SUCCEEDED(hr);
        if (FAILED(hr)) {
            hr = pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                          0,
                                          10000000,
                                          0,
                                          &wf,
                                          nullptr);
            if (FAILED(hr)) {
                m_error = L"麦克风初始化失败（不支持 16000Hz/16bit/单声道，错误码 " +
                          std::to_wstring(hr) + L"）。\n请更换麦克风或更新声卡驱动。";
                break;
            }
        }

        if (useEvent) {
            if (!hEvent || FAILED(pAudioClient->SetEventHandle(hEvent))) {
                m_error = L"设置录音事件失败";
                break;
            }
        }
        if (FAILED(pAudioClient->GetService(__uuidof(IAudioCaptureClient), (void**)&pCapture))) {
            m_error = L"获取音频采集客户端失败";
            break;
        }
        if (FAILED(pAudioClient->Start())) {
            m_error = L"启动录音失败，请确认麦克风未被其他程序独占占用";
            break;
        }

        const DWORD deadline = ::GetTickCount() + static_cast<DWORD>(m_maxSeconds) * 1000;
        pcm.reserve(static_cast<size_t>(kByteRate) * m_maxSeconds + 1024);

        // 采集循环：任何一次迭代都会检查停止事件，保证 Stop() 能立即生效
        while (true) {
            if (::WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0) break;
            if (::GetTickCount() >= deadline) break;

            if (useEvent) {
                // 等待音频数据到达，最多 100ms（超时后回到循环顶检查停止信号）
                ::WaitForSingleObject(hEvent, 100);
            } else {
                ::Sleep(50);
            }

            // 排空当前就绪的音频包
            for (;;) {
                if (::WaitForSingleObject(m_stopEvent, 0) == WAIT_OBJECT_0) break;

                UINT32 packetFrames = 0;
                if (FAILED(pCapture->GetNextPacketSize(&packetFrames)) || packetFrames == 0) break;

                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                HRESULT hrGet = pCapture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hrGet)) break;
                if (frames == 0) {
                    // 防御：未取到帧时释放空包并退出内层循环，避免死循环
                    pCapture->ReleaseBuffer(0);
                    break;
                }

                if (data) {
                    pcm.insert(pcm.end(), data, data + static_cast<size_t>(frames) * kBlockAlign);
                } else {
                    // 静音或空数据包同样计入时长，写入零
                    pcm.insert(pcm.end(), static_cast<size_t>(frames) * kBlockAlign, 0);
                }
                pCapture->ReleaseBuffer(frames);
            }
        }

        pAudioClient->Stop();
    } while (false);

    if (hEvent) ::CloseHandle(hEvent);
    if (pCapture) pCapture->Release();
    if (pAudioClient) pAudioClient->Release();
    if (pDevice) pDevice->Release();
    if (pEnumerator) pEnumerator->Release();

    ::CoUninitialize();

    BuildWav(pcm);
    ::InterlockedExchange(&m_recording, 0);
}

void WasapiRecorder::BuildWav(const std::vector<uint8_t>& pcm) {
    uint32_t dataSize = static_cast<uint32_t>(pcm.size());
    m_wav.resize(44 + dataSize);

    auto put16 = [this](size_t off, uint16_t v) {
        m_wav[off] = static_cast<uint8_t>(v & 0xFF);
        m_wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    };
    auto put32 = [this](size_t off, uint32_t v) {
        m_wav[off] = static_cast<uint8_t>(v & 0xFF);
        m_wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        m_wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFF);
        m_wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFF);
    };

    std::memcpy(&m_wav[0], "RIFF", 4);
    put32(4, 36 + dataSize);
    std::memcpy(&m_wav[8], "WAVE", 4);
    std::memcpy(&m_wav[12], "fmt ", 4);
    put32(16, 16);                       // fmt chunk size
    put16(20, 1);                        // PCM
    put16(22, kChannels);
    put32(24, kSampleRate);
    put32(28, kByteRate);
    put16(32, kBlockAlign);
    put16(34, kBitsPerSample);
    std::memcpy(&m_wav[36], "data", 4);
    put32(40, dataSize);
    if (dataSize > 0) {
        std::memcpy(&m_wav[44], pcm.data(), dataSize);
    }
}
