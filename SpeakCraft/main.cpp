// ============================================================================
// SpeakCraft - Windows C++ 英语口语AI练习助手
// 纯 Win32 API + RC 资源，无 MFC/Qt/Electron，无第三方 DLL 依赖
// ============================================================================

#include <windows.h>
#include <mmreg.h>
#include <commctrl.h>
#include <process.h>
#include <sapi.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "resource.h"
#include "audio_wasapi.h"
#include "base64.h"
#include "book_json.h"
#include "config_ini.h"
#include "eval_api.h"
#include "json.hpp"
#include "llm_api.h"
#include "wav_util.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "sapi.lib")
#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace
{

	constexpr UINT WM_APP_STATUS = WM_APP + 1;
	constexpr UINT WM_APP_EVAL_RESULT = WM_APP + 2;
	constexpr UINT WM_APP_CHAT_RESULT = WM_APP + 3;
	constexpr UINT WM_APP_SPEECH_DONE = WM_APP + 4;
	constexpr UINT WM_APP_EVAL_SCORE = WM_APP + 5;
	constexpr UINT WM_APP_EVAL_FEEDBACK = WM_APP + 6;
	constexpr UINT WM_APP_RECORD_PLAY_DONE = WM_APP + 7;
	constexpr UINT WM_APP_RECORD_PLAY_ERROR = WM_APP + 8;
	constexpr UINT WM_APP_SPEECH_ERROR = WM_APP + 9;
	constexpr UINT WM_APP_SPEECH_STOPPED = WM_APP + 10;
	constexpr UINT WM_APP_RECORD_PLAY_STOPPED = WM_APP + 11;
	constexpr UINT_PTR kRecordPollTimer = 1;
	// 界面线程等待音频线程退出的上限，避免驱动异常时冻结数秒；超时后保留句柄并提示稍后重试。
	constexpr DWORD kAudioStopWaitMs = 1500;
	// 后台线程发出完成/错误消息后通常立刻退出；界面只做极短回收，超时则留给后续操作再回收。
	constexpr DWORD kThreadRecycleWaitMs = 200;
	// 录音线程异常看门狗：超过 25 秒仍在录制，或手动停止后超过 10 秒仍未退出，就在状态栏提示。
	ULONGLONG g_recordStartTick = 0;
	ULONGLONG g_recordStopTick = 0;
	bool g_recordHangWarned = false;
	bool g_recordFinalizeWaiting = false;

	HINSTANCE g_hInst = nullptr;

	BookManager g_books;
	EvalConfig g_eval;
	LlmConfig g_llm;
	Limits g_limits;
	WasapiRecorder g_recorder;

	int g_currentBook = 0;
	int g_currentLesson = 0;
	size_t g_sentenceIndex = 0;
	bool g_freeMode = false;
	bool g_processing = false;
	bool g_speaking = false;
	// 状态栏当前文字是否仍由“朗读示范”流程设置（朗读自然结束后只有此时才把状态改成完成提示，
	// 避免把刚显示出来的评测结论/加载提示冲掉）。
	bool g_speechOwnsStatus = false;
	bool g_playingRecording = false;
	bool g_playStopRequested = false;
	std::atomic<unsigned> g_playGeneration{ 0 }; // 每次录音播放递增，用于丢弃上一轮线程的陈旧消息
	std::vector<uint8_t> g_lastRecording;
	HANDLE g_playThread = nullptr;
	HANDLE g_playStopEvent = nullptr;
	HWND g_mainHwnd = nullptr;
	std::vector<std::wstring> g_chatHistory; // 自由对话历史（助手回复，旧→新）

	// 朗读示范：SAPI 合成到内存 WAV 并做增益放大后，用 waveOut 播放。
	HANDLE g_speechThread = nullptr;
	HANDLE g_speechStopEvent = nullptr;
	std::atomic<unsigned> g_speechGeneration{ 0 }; // 每次朗读递增，用于丢弃上一轮线程的陈旧消息

	INT_PTR CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
	void EndProcessing(HWND hwnd);
	bool StopRecordPlayback(HWND hwnd);
	bool StopSpeaking(HWND hwnd, bool resetButton);
	void ClearResultUi(HWND hwnd);
	void ClearLastRecordingUi(HWND hwnd);
	bool HasRecordableTarget();
	bool HasPlayableRecording();
	void RefreshIdleActionButtons(HWND hwnd);
	bool StopAudioBeforeNavigate(HWND hwnd);
	bool WaitAndReleaseHandle(HANDLE& h, DWORD timeoutMs);
	std::wstring TrimWide(const std::wstring& s);
	bool SpTokenIsEnglish(ISpObjectToken* tok);
	struct SpeechPlayParams
	{
		HWND hwnd = nullptr;
		std::wstring text;
		HANDLE stopEvent = nullptr;
		unsigned generation = 0;
	};
	struct SpeechErrorMsg
	{
		unsigned generation = 0;
		std::wstring text;
	};

	using WavInfo = speakcraft::PcmWavInfo;
	// 播放线程的 PCM 与 WAVEHDR 必须一起存活到音频驱动明确归还缓冲区为止。
	// 若 CloseWaveOutSafely 重试后仍无法关闭设备，线程会故意保留整个对象到进程退出，
	// 避免栈上 WAVEHDR / 堆上 PCM 在驱动仍引用时被销毁造成释放后使用。
	struct WaveOutBuffer
	{
		HWAVEOUT hWaveOut = nullptr;
		WAVEHDR hdr{};
		std::vector<uint8_t> wav;
	};
	void AbandonWaveOutBuffer(std::unique_ptr<WaveOutBuffer> buf)
	{
		if (buf) (void)buf.release();
	}
	bool ParseWavData(const std::vector<uint8_t>& wav, WavInfo& info);
	bool SynthesizeSpeechToWav(const std::wstring& text, std::vector<uint8_t>& wav, std::wstring& error);
	void AmplifySpeechWav(std::vector<uint8_t>& wav, const WavInfo& info);
	unsigned __stdcall SpeechPlayThread(LPVOID lp);

	// ---- 结果结构（后台线程 -> UI 线程） --------------------------------------

	struct EvalFlowResult
	{
		bool ok = false;
		std::wstring error;
		double total = 0.0;
		double acc = 0.0;
		double flu = 0.0;
		double comp = 0.0;
		std::wstring wordsText;
		std::wstring feedback;
	};

	// 评测评分即时返回：评测完成即先显示分数，不等大模型点评。
	struct EvalScoreResult
	{
		bool ok = false;
		std::wstring error;
		double total = 0.0;
		double acc = 0.0;
		double flu = 0.0;
		double comp = 0.0;
		std::wstring wordsText;
		// 是否真的还会生成 AI 教学点评（点评开关打开且大模型已配置），用于决定评分阶段的状态文案。
		bool waitingFeedback = false;
	};

	struct ChatFlowResult
	{
		bool ok = false;
		std::wstring error;
		std::wstring feedback;
	};

	struct ProcessParams
	{
		HWND hwnd = nullptr;
		std::vector<uint8_t> wav;
		std::wstring refText;
		bool freeMode = false;
		EvalConfig eval;   // 在主线程做配置快照，避免与设置保存并发读写
		LlmConfig llm;
		Limits limits;     // 额度上限也用界面内存值，避免 INI 写入失败时与界面显示不一致
		std::vector<std::wstring> chatHistory;
	};

	struct RecordingPlayParams
	{
		HWND hwnd = nullptr;
		std::vector<uint8_t> wav;
		HANDLE stopEvent = nullptr;
		unsigned generation = 0;
	};

	// ---- 窗口缩放布局 ---------------------------------------------------------

	struct ControlLayout
	{
		HWND hwnd = nullptr;
		RECT rc{}; // 相对于主窗口客户区的初始像素矩形
	};

	std::vector<ControlLayout> g_mainLayout;
	RECT g_mainClientInit{};
	POINT g_minTrackSize{};
	POINT g_baseMinTrackSize{};
	UINT g_initialDpi = 96;
	bool g_mainLayoutReady = false;
	LOGFONTW g_baseLogFont{};
	bool g_hasBaseLogFont = false;
	HFONT g_scaledFont = nullptr;
	int g_scaledFontHeight = 0;

	struct LayoutEnumCtx
	{
		std::vector<ControlLayout>* layout = nullptr;
		bool failed = false;
		HWND root = nullptr;
	};

	BOOL CALLBACK CaptureLayoutEnumProc(HWND child, LPARAM lParam)
	{
		auto* ctx = reinterpret_cast<LayoutEnumCtx*>(lParam);
		try
		{
			// EnumChildWindows 会递归枚举后代窗口；只记录主对话框的直接子控件，
			// 避免把组合框等控件的内部子窗口当普通布局项移动/改字体。
			if (!ctx->root || ::GetParent(child) != ctx->root) return TRUE;
			RECT rc{};
			if (!::GetWindowRect(child, &rc)) return TRUE;
			HWND parent = ::GetParent(child);
			if (parent) ::MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&rc), 2);
			ctx->layout->push_back({child, rc});
		}
		catch (...)
		{
			ctx->failed = true;
			return FALSE;
		}
		return TRUE;
	}

	// 根据窗口缩放比例同步缩放控件字体，避免“控件变大、字还是很小”。
	void UpdateLayoutFont(double scale)
	{
		if (!g_hasBaseLogFont) return;
		if (!(scale > 0.0)) return;
		// 允许按比例缩小：从高 DPI 显示器拖回低 DPI 时控件会变小，字体也必须跟着缩小，
		// 否则会出现“控件缩小、字体仍保持初始高 DPI 大小”的裁切/拥挤。
		int target = static_cast<int>(std::lround(g_baseLogFont.lfHeight * scale));
		if (target == 0) target = g_baseLogFont.lfHeight;
		if (target > -1) target = -1;
		if (target == g_scaledFontHeight) return;

		LOGFONTW lf = g_baseLogFont;
		lf.lfHeight = target;
		HFONT hf = ::CreateFontIndirectW(&lf);
		if (!hf) return;

		for (const auto& l : g_mainLayout)
		{
			if (::IsWindow(l.hwnd))
			{
				::SendMessageW(l.hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(hf), FALSE);
			}
		}
		if (g_scaledFont) ::DeleteObject(g_scaledFont);
		g_scaledFont = hf;
		g_scaledFontHeight = target;
	}

	void CaptureMainLayout(HWND hwnd)
	{
		g_mainLayout.clear();
		::GetClientRect(hwnd, &g_mainClientInit);
		if (g_mainClientInit.right <= 0 || g_mainClientInit.bottom <= 0) return;

		std::vector<ControlLayout> layout;
		LayoutEnumCtx ctx{ &layout, false, hwnd };
		::EnumChildWindows(hwnd, CaptureLayoutEnumProc, reinterpret_cast<LPARAM>(&ctx));
		if (ctx.failed)
		{
			g_mainLayoutReady = false;
			return;
		}

		g_mainLayoutReady = !layout.empty();
		if (!g_mainLayoutReady) return;
		g_mainLayout.swap(layout);

		HFONT baseFont = reinterpret_cast<HFONT>(::SendMessageW(hwnd, WM_GETFONT, 0, 0));
		if (baseFont && ::GetObjectW(baseFont, sizeof(g_baseLogFont), &g_baseLogFont) == sizeof(LOGFONTW))
		{
			g_hasBaseLogFont = true;
			g_scaledFontHeight = g_baseLogFont.lfHeight;
		}

		// 以初始窗口尺寸作为最小跟踪尺寸，避免被缩得太小；初始 DPI 用于跨显示器时按比例换算最小尺寸。
		RECT wr{};
		::GetWindowRect(hwnd, &wr);
		g_minTrackSize.x = wr.right - wr.left;
		g_minTrackSize.y = wr.bottom - wr.top;
		g_baseMinTrackSize = g_minTrackSize;
		const UINT dpi = ::GetDpiForWindow(hwnd);
		g_initialDpi = dpi != 0 ? dpi : 96;
	}

	void ApplyMainLayout(HWND hwnd, int clientW, int clientH)
	{
		(void)hwnd;
		if (!g_mainLayoutReady) return;
		if (clientW <= 0 || clientH <= 0) return;
		if (g_mainClientInit.right <= 0 || g_mainClientInit.bottom <= 0) return;

		const double sx = static_cast<double>(clientW) / g_mainClientInit.right;
		const double sy = static_cast<double>(clientH) / g_mainClientInit.bottom;
		UpdateLayoutFont((std::min)(sx, sy));

		HDWP hdwp = ::BeginDeferWindowPos(static_cast<int>(g_mainLayout.size()));
		for (const auto& l : g_mainLayout)
		{
			if (!::IsWindow(l.hwnd)) continue;
			RECT rc{};
			rc.left = ::MulDiv(l.rc.left, clientW, g_mainClientInit.right);
			rc.top = ::MulDiv(l.rc.top, clientH, g_mainClientInit.bottom);
			rc.right = ::MulDiv(l.rc.right, clientW, g_mainClientInit.right);
			rc.bottom = ::MulDiv(l.rc.bottom, clientH, g_mainClientInit.bottom);
			const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
			const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
			if (hdwp)
			{
				HDWP next = ::DeferWindowPos(hdwp, l.hwnd, nullptr, rc.left, rc.top, w, h,
					SWP_NOZORDER | SWP_NOACTIVATE);
				if (next) { hdwp = next; continue; }
				// 批处理中途失败：先把此前成功的项应用掉，并清空句柄，避免继续使用失效句柄。
				::EndDeferWindowPos(hdwp);
				hdwp = nullptr;
			}
			::MoveWindow(l.hwnd, rc.left, rc.top, w, h, TRUE);
		}
		if (hdwp) ::EndDeferWindowPos(hdwp);
	}

	// ---- 小工具函数 -----------------------------------------------------------

	void SetStatus(HWND hwnd, const wchar_t* text)
	{
		g_speechOwnsStatus = false;
		SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, text ? text : L"");
	}

	void SetStatus(HWND hwnd, const std::wstring& text)
	{
		g_speechOwnsStatus = false;
		SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, text.c_str());
	}

	void UpdateUsage(HWND hwnd)
	{
		try
		{
			const std::wstring usage = GetUsageText(g_limits);
			SetDlgItemTextW(hwnd, IDC_USAGE_STATIC, usage.c_str());
		}
		catch (...)
		{
			// 用量文本构造失败不影响评测结果展示。
		}
	}

	int GetSelectedBook(HWND hwnd)
	{
		LRESULT idx = SendDlgItemMessageW(hwnd, IDC_BOOK_COMBO, CB_GETCURSEL, 0, 0);
		if (idx == CB_ERR) return 0;
		return static_cast<int>(SendDlgItemMessageW(hwnd, IDC_BOOK_COMBO, CB_GETITEMDATA, idx, 0));
	}

	int GetSelectedLesson(HWND hwnd)
	{
		LRESULT idx = SendDlgItemMessageW(hwnd, IDC_LESSON_COMBO, CB_GETCURSEL, 0, 0);
		if (idx == CB_ERR) return 0;
		return static_cast<int>(SendDlgItemMessageW(hwnd, IDC_LESSON_COMBO, CB_GETITEMDATA, idx, 0));
	}

	// 停止音频超时导致导航被取消时，把下拉框恢复为当前停留的册/课。
	void SelectComboByData(HWND hwnd, int comboId, int value)
	{
		HWND cb = GetDlgItem(hwnd, comboId);
		if (!cb) return;
		const LRESULT count = SendMessageW(cb, CB_GETCOUNT, 0, 0);
		for (LRESULT i = 0; i < count; ++i)
		{
			const LRESULT data = SendMessageW(cb, CB_GETITEMDATA, i, 0);
			if (data != CB_ERR && static_cast<int>(data) == value)
			{
				SendMessageW(cb, CB_SETCURSEL, i, 0);
				return;
			}
		}
	}

	void ShowCurrentSentence(HWND hwnd)
	{
		size_t total = g_books.SentenceCount(g_currentBook, g_currentLesson);
		size_t current = (total == 0) ? 0 : ((g_sentenceIndex < total) ? (g_sentenceIndex + 1) : total);
		std::wstring progress = L"第 " + std::to_wstring(current) + L" / " + std::to_wstring(total) + L" 句";
		SetDlgItemTextW(hwnd, IDC_PROGRESS_STATIC, progress.c_str());

		std::wstring sentence;
		if (g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, sentence))
		{
			SetDlgItemTextW(hwnd, IDC_SENTENCE_STATIC, sentence.c_str());
		}
		else
		{
			SetDlgItemTextW(hwnd, IDC_SENTENCE_STATIC, L"（本课暂无句子）");
		}
		// 句子框是多行只读编辑框，切句/切换课程后滚回顶部，避免停留在上一句的滚动位置。
		if (HWND sentenceEdit = GetDlgItem(hwnd, IDC_SENTENCE_STATIC))
		{
			SendMessageW(sentenceEdit, EM_SETSEL, 0, 0);
			SendMessageW(sentenceEdit, EM_SCROLLCARET, 0, 0);
		}
	}

	// 只有线程确实已退出（WAIT_OBJECT_0）才关闭句柄；超时则保留句柄，供下次重试或程序退出时继续等待。
	bool WaitAndReleaseHandle(HANDLE& h, DWORD timeoutMs)
	{
		if (!h) return true;
		const DWORD r = ::WaitForSingleObject(h, timeoutMs);
		if (r == WAIT_OBJECT_0)
		{
			::CloseHandle(h);
			h = nullptr;
			return true;
		}
		return false;
	}

	// 停止朗读：统一入口，避免状态不同步；返回 false 表示线程超时仍未退出（句柄保留）。
	bool StopSpeaking(HWND hwnd, bool resetButton)
	{
		if (g_speechStopEvent) ::SetEvent(g_speechStopEvent);
		if (!WaitAndReleaseHandle(g_speechThread, kAudioStopWaitMs)) return false;
		g_speaking = false;
		g_speechOwnsStatus = false;
		if (resetButton && hwnd)
		{
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
		}
		return true;
	}

	// 朗读示范：支持再次点击停止；朗读结束后由播放线程通知自动复位按钮。
	void SpeakSentence(const std::wstring& text)
	{
		if (text.empty()) return;
		HWND hwnd = g_mainHwnd;
		if (hwnd && g_recorder.IsRecording())
		{
			SetStatus(hwnd, L"录音中，请先结束录音再播放朗读示范。");
			return;
		}

		// 朗读线程已经退出但 DONE 消息尚未处理时，g_speaking 仍为 true；
		// 此时不要把用户的点击误当成“停止”，直接收尾并按点击开始新一轮朗读。
		if (g_speaking && g_speechThread && ::WaitForSingleObject(g_speechThread, 0) == WAIT_OBJECT_0)
		{
			WaitAndReleaseHandle(g_speechThread, 0);
			g_speaking = false;
			if (hwnd) SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
		}
		if (g_speaking)
		{
			if (!StopSpeaking(hwnd, true))
			{
				if (hwnd) SetStatus(hwnd, L"停止朗读超时，请稍后重试。");
				return;
			}
			if (hwnd) SetStatus(hwnd, L"已停止朗读。");
			return;
		}
		// 上一次朗读线程可能刚好结束但尚未回收，先尝试收尾，避免叠加新的播放线程。
		if (g_speechThread && !WaitAndReleaseHandle(g_speechThread, 0))
		{
			if (hwnd) SetStatus(hwnd, L"上一次朗读仍在收尾，请稍后重试。");
			return;
		}

		// 播放示范朗读前，先停止正在播放的当前录音，避免两个声音叠加。
		if (g_playingRecording || g_playThread)
		{
			if (!StopRecordPlayback(hwnd))
			{
				if (hwnd) SetStatus(hwnd, L"停止录音播放超时，请稍后重试。");
				return;
			}
		}

		// SAPI 合成和峰值归一化放大都放到朗读线程里做，避免长句或语音驱动慢时冻结主界面。
		if (!g_speechStopEvent)
		{
			g_speechStopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			if (!g_speechStopEvent)
			{
				if (hwnd) SetStatus(hwnd, L"创建朗读控制事件失败。");
				return;
			}
		}
		::ResetEvent(g_speechStopEvent);

		SpeechPlayParams* p = nullptr;
		try
		{
			p = new SpeechPlayParams();
			p->hwnd = hwnd;
			p->text = text;
			p->stopEvent = g_speechStopEvent;
			p->generation = ++g_speechGeneration;
		}
		catch (...)
		{
			delete p;
			if (hwnd) SetStatus(hwnd, L"准备朗读时内存不足，请重试。");
			return;
		}
		g_speechThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, SpeechPlayThread, p, 0, nullptr));
		if (!g_speechThread)
		{
			delete p;
			if (hwnd) SetStatus(hwnd, L"创建朗读播放线程失败。");
			return;
		}

		g_speaking = true;
		if (hwnd)
		{
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"停止朗读");
			SetStatus(hwnd, L"正在准备朗读示范…（再次点击可停止）");
			g_speechOwnsStatus = true; // 后续只有朗读自然结束才把这条状态改成完成提示
		}
	}

	// 停止播放当前录音（内部使用；不修改状态栏文案）。
	bool StopRecordPlayback(HWND hwnd)
	{
		if (!g_playingRecording && !g_playThread) return true;

		// 不递增 generation：这样等待超时后线程真正退出时发送的
		// WM_APP_RECORD_PLAY_STOPPED 仍与当前轮次匹配，可以自动复位界面。
		// 新一轮播放会在 TogglePlayRecording 中递增 generation，旧消息随之失效。
		g_playStopRequested = true;
		if (g_playStopEvent) ::SetEvent(g_playStopEvent);

		// 等待超时也不要关闭仍在运行的线程句柄，否则会留下使用已释放事件的孤儿线程。
		if (!WaitAndReleaseHandle(g_playThread, kAudioStopWaitMs)) return false;

		g_playingRecording = false;
		if (hwnd)
		{
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
		}
		return true;
	}

	// 解析 WAV 的 fmt / data 块，复用 wav_util.h 的公共实现，避免与评测校验规则漂移。
	bool ParseWavData(const std::vector<uint8_t>& wav, WavInfo& info)
	{
		return speakcraft::ParsePcmWav(wav, info);
	}

	// 读取 SAPI 语音 token 的 Attributes/Language（十六进制 LCID），判断主语言是否为英语。
	bool SpTokenIsEnglish(ISpObjectToken* tok)
	{
		if (!tok) return false;
		ISpDataKey* attrs = nullptr;
		if (FAILED(tok->OpenKey(L"Attributes", &attrs)) || !attrs) return false;
		bool english = false;
		LPWSTR lang = nullptr;
		if (SUCCEEDED(attrs->GetStringValue(L"Language", &lang)) && lang)
		{
			wchar_t* end = nullptr;
			const unsigned long lcid = std::wcstoul(lang, &end, 16);
			if (end != lang && lcid != 0 && (lcid & 0x3FFul) == 0x09ul) english = true; // LANG_ENGLISH = 0x09
			::CoTaskMemFree(lang);
		}
		attrs->Release();
		return english;
	}

	// 优先选择英文 SAPI 语音；先枚举 en-US，再回退到任意英文区域（en-GB/en-AU 等），
	// 最后才保持默认 voice，避免只有非美式英文语音的系统用中文语音读英文。
	void SelectEnglishVoice(ISpVoice* pVoice)
	{
		if (!pVoice) return;
		ISpObjectTokenCategory* cat = nullptr;
		HRESULT hr = ::CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL,
			__uuidof(ISpObjectTokenCategory), reinterpret_cast<void**>(&cat));
		if (FAILED(hr) || !cat) return;

		hr = cat->SetId(SPCAT_VOICES, FALSE);
		if (SUCCEEDED(hr))
		{
			bool selected = false;
			IEnumSpObjectTokens* enUs = nullptr;
			if (SUCCEEDED(cat->EnumTokens(L"Language=409", nullptr, &enUs)) && enUs)
			{
				ISpObjectToken* tok = nullptr;
				if (SUCCEEDED(enUs->Item(0, &tok)) && tok)
				{
					selected = SUCCEEDED(pVoice->SetVoice(tok));
					tok->Release();
				}
				enUs->Release();
			}
			if (!selected)
			{
				IEnumSpObjectTokens* all = nullptr;
				if (SUCCEEDED(cat->EnumTokens(nullptr, nullptr, &all)) && all)
				{
					ISpObjectToken* tok = nullptr;
					while (all->Next(1, &tok, nullptr) == S_OK && tok)
					{
						if (SpTokenIsEnglish(tok) && SUCCEEDED(pVoice->SetVoice(tok)))
						{
							tok->Release();
							break;
						}
						tok->Release();
						tok = nullptr;
					}
					all->Release();
				}
			}
		}
		cat->Release();
	}

	// 用 SAPI 将句子同步合成为 16kHz/16bit/单声道 WAV 临时文件，读入内存后删除临时文件。
	bool SynthesizeSpeechToWav(const std::wstring& text, std::vector<uint8_t>& wav, std::wstring& error)
	{
		wav.clear();
		error.clear();

		wchar_t tmpDir[MAX_PATH] = {};
		DWORD n = ::GetTempPathW(MAX_PATH, tmpDir);
		if (n == 0 || n >= MAX_PATH)
		{
			error = L"无法获取系统临时目录。";
			return false;
		}
		wchar_t tmpFile[MAX_PATH] = {};
		if (!::GetTempFileNameW(tmpDir, L"spc", 0, tmpFile))
		{
			error = L"无法创建语音合成临时文件。";
			return false;
		}
		// 不再先删文件再由 SAPI 重建：保留 GetTempFileNameW 创建的唯一文件，让 SPFM_CREATE_ALWAYS
		// 直接截断覆盖，避免“删除后到 SAPI 重建前”被其他进程抢占路径的 TOCTOU 窗口。
		// 临时文件在函数任何返回/异常路径上都自动删除。
		struct TempFileGuard
		{
			const wchar_t* path = nullptr;
			~TempFileGuard() { if (path) ::DeleteFileW(path); }
		} tempFileGuard{tmpFile};
		struct LocalFileGuard
		{
			HANDLE handle = INVALID_HANDLE_VALUE;
			~LocalFileGuard()
			{
				if (handle != INVALID_HANDLE_VALUE) ::CloseHandle(handle);
			}
		};
		ISpVoice* pVoice = nullptr;
		ISpStream* pStream = nullptr;
		HRESULT hr = ::CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL,
			__uuidof(ISpVoice), reinterpret_cast<void**>(&pVoice));
		if (FAILED(hr) || !pVoice)
		{
			error = L"语音引擎初始化失败，可能是系统未安装可用的语音包。";
			return false;
		}
		SelectEnglishVoice(pVoice);

		hr = ::CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_ALL,
			__uuidof(ISpStream), reinterpret_cast<void**>(&pStream));
		WAVEFORMATEX fmt = {};
		fmt.wFormatTag = WAVE_FORMAT_PCM;
		fmt.nChannels = 1;
		fmt.nSamplesPerSec = 16000;
		fmt.wBitsPerSample = 16;
		fmt.nBlockAlign = 2;
		fmt.nAvgBytesPerSec = 16000 * 2;

		if (SUCCEEDED(hr) && pStream)
		{
			hr = pStream->BindToFile(tmpFile, SPFM_CREATE_ALWAYS, &SPDFID_WaveFormatEx, &fmt, 0);
		}
		if (SUCCEEDED(hr) && pStream)
		{
			hr = pVoice->SetOutput(pStream, FALSE);
		}
		if (SUCCEEDED(hr))
		{
			pVoice->SetVolume(100);
			pVoice->SetRate(0);
			hr = pVoice->Speak(text.c_str(), SPF_DEFAULT | SPF_IS_NOT_XML, nullptr);
		}

		pVoice->SetOutput(nullptr, FALSE);
		if (pStream) pStream->Close();
		if (pStream) pStream->Release();
		pVoice->Release();

		if (FAILED(hr))
		{
			wchar_t buf[128] = {};
			_snwprintf_s(buf, _TRUNCATE, L"语音合成失败（0x%08lX），可能是系统未安装英文语音包。",
				static_cast<unsigned long>(hr));
			error = buf;
			return false;
		}

		HANDLE hFile = ::CreateFileW(tmpFile, GENERIC_READ, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile == INVALID_HANDLE_VALUE)
		{
			error = L"无法读取语音合成结果。";
			return false;
		}
		LocalFileGuard fileGuard{hFile};
		LARGE_INTEGER fileSize = {};
		if (!::GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 44 ||
			fileSize.QuadPart > 64LL * 1024 * 1024)
		{
			error = L"语音合成结果为空或过大。";
			return false;
		}
		try
		{
			wav.resize(static_cast<size_t>(fileSize.QuadPart));
		}
		catch (...)
		{
			wav.clear();
			error = L"内存不足，无法读取语音合成结果。";
			return false;
		}
		DWORD read = 0;
		BOOL okRead = ::ReadFile(hFile, wav.data(), static_cast<DWORD>(wav.size()), &read, nullptr);
		if (!okRead || read != wav.size())
		{
			wav.clear();
			error = L"读取语音合成结果失败。";
			return false;
		}
		return true;
	}

	// 对 PCM 朗读音频做峰值归一化放大（目标峰值约 -1dBFS，最高 8 倍约 +18dB），避免默认朗读声音偏小。
	// 支持 8/16/24/32bit 整数 PCM，并做饱和截断避免破音。
	void AmplifySpeechWav(std::vector<uint8_t>& wav, const WavInfo& info)
	{
		if (info.wf.wFormatTag != WAVE_FORMAT_PCM) return;
		const uint16_t bits = info.wf.wBitsPerSample;
		if (bits != 8 && bits != 16 && bits != 24 && bits != 32) return;
		if (info.dataOffset + info.dataSize > wav.size()) return;

		const size_t bytesPerSample = bits / 8;
		const size_t samples = info.dataSize / bytesPerSample;
		if (samples == 0) return;

		uint8_t* data = wav.data() + info.dataOffset;
		auto readSample = [data, bits, bytesPerSample](size_t idx) -> int64_t {
			const uint8_t* p = data + idx * bytesPerSample;
			switch (bits)
			{
			case 8:
				return static_cast<int64_t>(p[0]) - 128;
			case 16:
				return static_cast<int16_t>(static_cast<uint16_t>(p[0]) |
					(static_cast<uint16_t>(p[1]) << 8));
			case 24:
			{
				int32_t v = static_cast<int32_t>(p[0]) |
					(static_cast<int32_t>(p[1]) << 8) |
					(static_cast<int32_t>(p[2]) << 16);
				if (v & 0x800000) v |= ~static_cast<int32_t>(0xFFFFFF);
				return v;
			}
			case 32:
			default:
			{
				int32_t v = 0;
				std::memcpy(&v, p, sizeof(v));
				return v;
			}
			}
		};

		int64_t rawPeak = 0;
		for (size_t i = 0; i < samples; ++i)
		{
			const int64_t s = readSample(i);
			const uint64_t a = s < 0 ? static_cast<uint64_t>(-(s + 1)) + 1 : static_cast<uint64_t>(s);
			if (a > static_cast<uint64_t>(rawPeak)) rawPeak = static_cast<int64_t>(a);
		}
		if (rawPeak <= 0) return;

		const double fullScale = (bits == 8) ? 127.0 : (bits == 16) ? 32767.0 : (bits == 24) ? 8388607.0 : 2147483647.0;
		const double targetPeak = 0.90 * fullScale;
		double gain = targetPeak / static_cast<double>(rawPeak);
		if (gain > 8.0) gain = 8.0; // 最高约 +18dB；SAPI 文件输出底噪接近数字静音，不会明显放大环境噪声
		if (gain <= 1.02) return;

		for (size_t i = 0; i < samples; ++i)
		{
			const double scaled = static_cast<double>(readSample(i)) * gain;
			int64_t v = static_cast<int64_t>(scaled);
			if (bits == 8)
			{
				if (v > 127) v = 127;
				if (v < -128) v = -128;
				data[i] = static_cast<uint8_t>(v + 128);
			}
			else if (bits == 16)
			{
				if (v > 32767) v = 32767;
				if (v < -32768) v = -32768;
				const uint16_t u = static_cast<uint16_t>(static_cast<int16_t>(v));
				data[i * 2] = static_cast<uint8_t>(u & 0xFF);
				data[i * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFF);
			}
			else if (bits == 24)
			{
				if (v > 8388607) v = 8388607;
				if (v < -8388608) v = -8388608;
				const uint32_t u = static_cast<uint32_t>(static_cast<int32_t>(v));
				data[i * 3] = static_cast<uint8_t>(u & 0xFF);
				data[i * 3 + 1] = static_cast<uint8_t>((u >> 8) & 0xFF);
				data[i * 3 + 2] = static_cast<uint8_t>((u >> 16) & 0xFF);
			}
			else
			{
				if (scaled > 2147483647.0) v = 2147483647LL;
				if (scaled < -2147483648.0) v = -2147483648LL;
				const int32_t s32 = static_cast<int32_t>(v);
				std::memcpy(data + i * 4, &s32, sizeof(s32));
			}
		}
	}

	struct CoInitGuard
	{
		bool initialized = false;
		explicit CoInitGuard(DWORD flags = COINIT_APARTMENTTHREADED)
		{
			initialized = SUCCEEDED(::CoInitializeEx(nullptr, flags));
		}
		~CoInitGuard()
		{
			if (initialized) ::CoUninitialize();
		}
	};

	// 安全结束 waveOut：先确保已准备/正在播放的缓冲区归还，再关闭设备，避免线程退出后音频驱动仍引用栈上的 WAVEHDR/PCM。
	MMRESULT CloseWaveOutSafely(HWAVEOUT& hWaveOut, WAVEHDR* hdr)
	{
		if (!hWaveOut) return MMSYSERR_NOERROR;
		MMRESULT result = MMSYSERR_NOERROR;
		if (hdr)
		{
			MMRESULT unprep = ::waveOutUnprepareHeader(hWaveOut, hdr, sizeof(*hdr));
			if (unprep == WAVERR_STILLPLAYING)
			{
				::waveOutReset(hWaveOut);
				for (int i = 0; i < 200 && unprep == WAVERR_STILLPLAYING; ++i)
				{
					::Sleep(10);
					unprep = ::waveOutUnprepareHeader(hWaveOut, hdr, sizeof(*hdr));
				}
			}
			if (unprep != MMSYSERR_NOERROR) result = unprep;
		}
		MMRESULT closed = ::waveOutClose(hWaveOut);
		if (closed == WAVERR_STILLPLAYING)
		{
			::waveOutReset(hWaveOut);
			for (int i = 0; i < 200 && closed == WAVERR_STILLPLAYING; ++i)
			{
				::Sleep(10);
				closed = ::waveOutClose(hWaveOut);
			}
		}
		if (closed != MMSYSERR_NOERROR && result == MMSYSERR_NOERROR) result = closed;
		if (closed == MMSYSERR_NOERROR) hWaveOut = nullptr;
		return result;
	}

	unsigned __stdcall SpeechPlayThread(LPVOID lp)
	{
		auto* p = static_cast<SpeechPlayParams*>(lp);
		HWND hwnd = p->hwnd;
		std::wstring text = std::move(p->text);
		HANDLE stopEvent = p->stopEvent;
		const unsigned generation = p->generation;
		delete p;

		auto stopRequested = [stopEvent]() {
			return stopEvent && ::WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0;
			};

		auto postStopped = [hwnd, generation]() {
			if (hwnd)
				::PostMessageW(hwnd, WM_APP_SPEECH_STOPPED, static_cast<WPARAM>(generation), 0);
			};

		auto postError = [hwnd, generation](const wchar_t* msg) {
			if (!hwnd) return;
			SpeechErrorMsg* m = nullptr;
			try
			{
				m = new SpeechErrorMsg();
				m->generation = generation;
				m->text = msg ? msg : L"";
			}
			catch (...)
			{
				delete m;
				m = nullptr;
			}
			if (m && ::PostMessageW(hwnd, WM_APP_SPEECH_ERROR, static_cast<WPARAM>(generation), reinterpret_cast<LPARAM>(m)))
				return;
			delete m;
			// 错误文本分配失败或详细消息投递失败时，也投递一条空错误消息让界面复位；
			// 若队列仍无法接收，再退回到停止通知，避免 g_speaking/按钮永久卡住。
			if (!::PostMessageW(hwnd, WM_APP_SPEECH_ERROR, static_cast<WPARAM>(generation), 0))
				::PostMessageW(hwnd, WM_APP_SPEECH_STOPPED, static_cast<WPARAM>(generation), 0);
			};
		auto postErrorWithDetail = [&](const wchar_t* prefix, const std::wstring& detail) {
			try
			{
				std::wstring msg = (prefix ? prefix : L"") + detail;
				postError(msg.c_str());
			}
			catch (...)
			{
				// 异常处理路径不能因为错误文本再次分配失败而逃出或漏发复位通知。
				postError(L"朗读失败：发生内部异常（内存不足或语音组件异常）。");
			}
			};

		std::unique_ptr<WaveOutBuffer> waveBuf;
		auto releaseWaveBufSafely = [&]() {
			if (!waveBuf) return;
			CloseWaveOutSafely(waveBuf->hWaveOut, waveBuf->hdr.lpData ? &waveBuf->hdr : nullptr);
			if (waveBuf->hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
		};

		try
		{
			// 朗读线程自己初始化 COM，才能在后台调用 SAPI 合成而不占用 UI 线程。
			CoInitGuard comGuard;
			if (stopRequested()) { postStopped(); return 0; }

			// 用 SAPI 合成到内存 WAV，再对 PCM 做峰值归一化放大。
			// 直接走 SAPI 默认输出时音量上限固定为 100，部分系统语音/驱动下偏小；
			// 自己放 PCM 可以把峰值提升到约 -1dBFS，明显更响且不破音。
			std::vector<uint8_t> wav;
			std::wstring synthErr;
			if (!SynthesizeSpeechToWav(text, wav, synthErr))
			{
				if (!stopRequested()) postErrorWithDetail(L"朗读失败：", synthErr);
				else postStopped();
				return 0;
			}
			if (stopRequested()) { postStopped(); return 0; }

			WavInfo wi;
			if (wav.size() <= 44 || !ParseWavData(wav, wi))
			{
				if (!stopRequested()) postError(L"朗读失败：语音合成返回的音频格式无效。");
				else postStopped();
				return 0;
			}
			AmplifySpeechWav(wav, wi);
			if (stopRequested()) { postStopped(); return 0; }

			waveBuf = std::make_unique<WaveOutBuffer>();
			waveBuf->wav = std::move(wav);
			HWAVEOUT& hWaveOut = waveBuf->hWaveOut;
			WAVEHDR& hdr = waveBuf->hdr;
			MMRESULT mmr = ::waveOutOpen(&hWaveOut, WAVE_MAPPER, &wi.wf, 0, 0, CALLBACK_NULL);
			if (mmr != MMSYSERR_NOERROR)
			{
				waveBuf.reset(); // 设备未打开，缓冲区可以安全释放
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"朗读失败：打开音频输出设备失败（错误码 %u）。", mmr);
				if (!stopRequested()) postError(buf);
				else postStopped();
				return 0;
			}

			hdr.lpData = reinterpret_cast<LPSTR>(waveBuf->wav.data() + wi.dataOffset);
			hdr.dwBufferLength = wi.dataSize;

			mmr = ::waveOutPrepareHeader(hWaveOut, &hdr, sizeof(hdr));
			if (mmr != MMSYSERR_NOERROR)
			{
				CloseWaveOutSafely(hWaveOut, nullptr);
				if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"朗读失败：准备播放缓冲区失败（错误码 %u）。", mmr);
				if (!stopRequested()) postError(buf);
				else postStopped();
				return 0;
			}

			mmr = ::waveOutWrite(hWaveOut, &hdr, sizeof(hdr));
			if (mmr != MMSYSERR_NOERROR)
			{
				CloseWaveOutSafely(hWaveOut, &hdr);
				if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"朗读失败：播放音频失败（错误码 %u）。", mmr);
				if (!stopRequested()) postError(buf);
				else postStopped();
				return 0;
			}

			bool stopped = false;
			for (;;)
			{
				if (stopEvent)
				{
					if (::WaitForSingleObject(stopEvent, 20) == WAIT_OBJECT_0)
					{
						stopped = true;
						::waveOutReset(hWaveOut);
						break;
					}
				}
				else
				{
					::Sleep(20);
				}
				const DWORD flags = static_cast<DWORD>(::InterlockedCompareExchange(
					reinterpret_cast<volatile LONG*>(&hdr.dwFlags), 0, 0));
				if (flags & WHDR_DONE) break;
			}

			const MMRESULT closeMmr = CloseWaveOutSafely(hWaveOut, &hdr);
			// 关闭失败时驱动仍可能引用 hdr/PCM：故意保留整块缓冲区到进程退出，绝不释放。
			if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
			if (closeMmr != MMSYSERR_NOERROR)
			{
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"朗读结束但释放音频设备失败（错误码 %u）。", closeMmr);
				postError(buf);
				return 0;
			}
			if (stopped)
				postStopped();
			else if (hwnd)
				::PostMessageW(hwnd, WM_APP_SPEECH_DONE, static_cast<WPARAM>(generation), 0);
			return 0;
		}
		catch (const std::exception& e)
		{
			releaseWaveBufSafely();
			if (stopRequested())
			{
				postStopped();
			}
			else
			{
				try
				{
					postErrorWithDetail(L"朗读失败：", nlohmann::utf8_to_wide(e.what()));
				}
				catch (...)
				{
					postError(L"朗读失败：发生内部异常（内存不足或语音组件异常）。");
				}
			}
		}
		catch (...)
		{
			releaseWaveBufSafely();
			if (stopRequested()) postStopped();
			else postError(L"朗读失败：发生内部异常（内存不足或语音组件异常）。");
		}
		return 0;
	}

	unsigned __stdcall RecordingPlayThread(LPVOID lp)
	{
		auto* p = static_cast<RecordingPlayParams*>(lp);
		HWND hwnd = p->hwnd;
		std::vector<uint8_t> wav = std::move(p->wav);
		HANDLE stopEvent = p->stopEvent;
		const unsigned generation = p->generation;
		delete p;

		auto postError = [hwnd, generation](const wchar_t* msg) {
			std::wstring* s = nullptr;
			try
			{
				s = new std::wstring(msg);
			}
			catch (...)
			{
				s = nullptr;
			}
			if (!::PostMessageW(hwnd, WM_APP_RECORD_PLAY_ERROR, static_cast<WPARAM>(generation), reinterpret_cast<LPARAM>(s)))
			{
				delete s;
				// 即使错误文本分配失败或首个消息投递失败，也尝试通知界面复位，避免按钮卡在“停止播放”。
				::PostMessageW(hwnd, WM_APP_RECORD_PLAY_ERROR, static_cast<WPARAM>(generation), 0);
			}
			};

		auto postStopped = [hwnd, generation]() {
			if (hwnd)
				::PostMessageW(hwnd, WM_APP_RECORD_PLAY_STOPPED, static_cast<WPARAM>(generation), 0);
			};

		std::unique_ptr<WaveOutBuffer> waveBuf;
		auto releaseWaveBufSafely = [&]() {
			if (!waveBuf) return;
			CloseWaveOutSafely(waveBuf->hWaveOut, waveBuf->hdr.lpData ? &waveBuf->hdr : nullptr);
			if (waveBuf->hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
		};

		try
		{
			WavInfo wi;
			if (wav.size() <= 44 || !ParseWavData(wav, wi))
			{
				postError(L"录音数据无效，无法播放。");
				return 0;
			}

			waveBuf = std::make_unique<WaveOutBuffer>();
			waveBuf->wav = std::move(wav);
			HWAVEOUT& hWaveOut = waveBuf->hWaveOut;
			WAVEHDR& hdr = waveBuf->hdr;
			MMRESULT mmr = ::waveOutOpen(&hWaveOut, WAVE_MAPPER, &wi.wf, 0, 0, CALLBACK_NULL);
			if (mmr != MMSYSERR_NOERROR)
			{
				waveBuf.reset();
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"打开音频输出设备失败（错误码 %u）。", mmr);
				postError(buf);
				return 0;
			}

			hdr.lpData = reinterpret_cast<LPSTR>(waveBuf->wav.data() + wi.dataOffset);
			hdr.dwBufferLength = wi.dataSize;

			mmr = ::waveOutPrepareHeader(hWaveOut, &hdr, sizeof(hdr));
			if (mmr != MMSYSERR_NOERROR)
			{
				CloseWaveOutSafely(hWaveOut, nullptr);
				if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"准备播放缓冲区失败（错误码 %u）。", mmr);
				postError(buf);
				return 0;
			}

			mmr = ::waveOutWrite(hWaveOut, &hdr, sizeof(hdr));
			if (mmr != MMSYSERR_NOERROR)
			{
				CloseWaveOutSafely(hWaveOut, &hdr);
				if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"播放录音失败（错误码 %u）。", mmr);
				postError(buf);
				return 0;
			}

			// 轮询 WHDR_DONE，同时检查停止事件。dwFlags 由音频驱动线程写入，用 Interlocked 原子读取避免撕裂/数据竞争。
			bool stopped = false;
			for (;;)
			{
				if (stopEvent)
				{
					if (::WaitForSingleObject(stopEvent, 20) == WAIT_OBJECT_0)
					{
						stopped = true;
						::waveOutReset(hWaveOut); // 立即归还缓冲区并停止播放
						break;
					}
				}
				else
				{
					::Sleep(20);
				}
				const DWORD flags = static_cast<DWORD>(::InterlockedCompareExchange(
					reinterpret_cast<volatile LONG*>(&hdr.dwFlags), 0, 0));
				if (flags & WHDR_DONE)
				{
					break;
				}
			}

			const MMRESULT closeMmr = CloseWaveOutSafely(hWaveOut, &hdr);
			// 关闭失败时驱动仍可能引用 hdr/PCM：故意保留整块缓冲区到进程退出，绝不释放。
			if (hWaveOut) AbandonWaveOutBuffer(std::move(waveBuf));
			if (closeMmr != MMSYSERR_NOERROR)
			{
				wchar_t buf[96] = {};
				_snwprintf_s(buf, _TRUNCATE, L"播放结束但释放音频设备失败（错误码 %u）。", closeMmr);
				postError(buf);
				return 0;
			}

			if (stopped)
			{
				// 停止路径也必须发终态通知：StopRecordPlayback 等待超时后，
				// 这条补偿消息能在旧线程真正退出时自动复位按钮和 g_playingRecording;
				// 与朗读的 WM_APP_SPEECH_STOPPED 保持一致。
				postStopped();
			}
			else
			{
				::PostMessageW(hwnd, WM_APP_RECORD_PLAY_DONE, static_cast<WPARAM>(generation), 0);
			}
		}
		catch (...)
		{
			releaseWaveBufSafely();
			postError(L"播放录音发生内部异常（内存不足或音频设备异常）。");
		}
		return 0;
	}

	// 播放当前录音：再次点击停止；播放完成后自动复位按钮。
	void TogglePlayRecording(HWND hwnd)
	{
		if (g_recorder.IsRecording())
		{
			SetStatus(hwnd, L"录音中，请先结束录音。");
			return;
		}
		// 播放线程已经退出但 DONE/ERROR 消息尚未处理时，先回收陈旧句柄，
		// 不要把用户的点击误判成“停止播放”，与朗读示范逻辑保持一致。
		if (g_playThread && ::WaitForSingleObject(g_playThread, 0) == WAIT_OBJECT_0)
		{
			WaitAndReleaseHandle(g_playThread, 0);
			g_playingRecording = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
		}
		if (g_playingRecording || g_playThread)
		{
			if (!StopRecordPlayback(hwnd))
			{
				SetStatus(hwnd, L"停止播放超时，请稍后重试。");
				return;
			}
			SetStatus(hwnd, L"已停止播放录音。");
			return;
		}

		if (g_lastRecording.size() <= 44)
		{
			SetStatus(hwnd, L"暂无可播放的录音，请先录音。");
			return;
		}

		// 播放录音前，先停止示范朗读，避免声音叠加。
		if (g_speaking || g_speechThread)
		{
			if (!StopSpeaking(hwnd, true))
			{
				SetStatus(hwnd, L"停止朗读超时，请稍后重试。");
				return;
			}
		}

		if (!g_playStopEvent)
		{
			g_playStopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
			if (!g_playStopEvent)
			{
				SetStatus(hwnd, L"创建播放控制事件失败。");
				return;
			}
		}
		::ResetEvent(g_playStopEvent);
		g_playStopRequested = false;

		RecordingPlayParams* p = nullptr;
		try
		{
			p = new RecordingPlayParams();
			p->hwnd = hwnd;
			p->wav = g_lastRecording; // 拷贝，避免播放期间被修改。
			p->stopEvent = g_playStopEvent;
			p->generation = ++g_playGeneration;
		}
		catch (...)
		{
			delete p;
			SetStatus(hwnd, L"准备播放录音时内存不足，请稍后重试。");
			return;
		}
		g_playThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, RecordingPlayThread, p, 0, nullptr));
		if (!g_playThread)
		{
			delete p;
			SetStatus(hwnd, L"创建播放线程失败。");
			return;
		}

		g_playingRecording = true;
		SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"停止播放");
		SetStatus(hwnd, L"正在播放当前录音…（再次点击停止）");
	}

	// ---- 教材导航 -------------------------------------------------------------

	void PopulateLessons(HWND hwnd)
	{
		HWND cb = GetDlgItem(hwnd, IDC_LESSON_COMBO);
		SendMessageW(cb, CB_RESETCONTENT, 0, 0);
		for (int lesson : g_books.LessonNumbersForBook(g_currentBook))
		{
			std::wstring label = L"第" + std::to_wstring(lesson) + L"课";
			LRESULT idx = SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)label.c_str());
			SendMessageW(cb, CB_SETITEMDATA, idx, (LPARAM)lesson);
		}
		SendMessageW(cb, CB_SETCURSEL, 0, 0);
	}

	void ClearResultUi(HWND hwnd)
	{
		if (!hwnd) return;
		SetDlgItemTextW(hwnd, IDC_SCORE_STATIC, L"总分：--");
		SetDlgItemTextW(hwnd, IDC_ACCURACY_STATIC, L"准确度：--");
		SetDlgItemTextW(hwnd, IDC_FLUENCY_STATIC, L"流利度：--");
		SetDlgItemTextW(hwnd, IDC_COMPLETION_STATIC, L"完整度：--");
		SetDlgItemTextW(hwnd, IDC_WORDS_STATIC, L"");
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, L"AI 教学点评将显示在这里。");
	}

	// 切换句子/课时/模式后，上一句的录音不再对应当前屏幕内容，必须清掉并禁用“播放录音”。
	void ClearLastRecordingUi(HWND hwnd)
	{
		g_lastRecording.clear();
		if (!hwnd) return;
		SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), FALSE);
	}

	// 切课/切句/切模式前停止正在进行的朗读与录音播放，避免声音与屏幕内容不一致。
	// 返回 false 表示音频线程超时未停，调用方应取消本次导航并恢复控件显示。
	bool StopAudioBeforeNavigate(HWND hwnd)
	{
		bool stopped = false;
		if (g_speaking || g_speechThread)
		{
			if (!StopSpeaking(hwnd, true))
			{
				if (hwnd) SetStatus(hwnd, L"停止朗读超时，已取消切换，请稍后重试。");
				return false;
			}
			stopped = true;
		}
		if (g_playingRecording || g_playThread)
		{
			if (!StopRecordPlayback(hwnd))
			{
				if (hwnd) SetStatus(hwnd, L"停止录音播放超时，已取消切换，请稍后重试。");
				return false;
			}
			stopped = true;
		}
		if (stopped && hwnd && !g_processing && !g_recorder.IsRecording())
			SetStatus(hwnd, L"已停止播放，点击“朗读示范”可听标准发音。");
		return true;
	}

	void OnBookChanged(HWND hwnd)
	{
		if (!StopAudioBeforeNavigate(hwnd))
		{
			SelectComboByData(hwnd, IDC_BOOK_COMBO, g_currentBook);
			return;
		}
		g_currentBook = GetSelectedBook(hwnd);
		PopulateLessons(hwnd);
		g_currentLesson = GetSelectedLesson(hwnd);
		g_sentenceIndex = 0;
		ClearResultUi(hwnd);
		ClearLastRecordingUi(hwnd);
		ShowCurrentSentence(hwnd);
		if (!g_processing && !g_recorder.IsRecording()) RefreshIdleActionButtons(hwnd);
	}

	void OnLessonChanged(HWND hwnd)
	{
		if (!StopAudioBeforeNavigate(hwnd))
		{
			SelectComboByData(hwnd, IDC_LESSON_COMBO, g_currentLesson);
			return;
		}
		g_currentLesson = GetSelectedLesson(hwnd);
		g_sentenceIndex = 0;
		ClearResultUi(hwnd);
		ClearLastRecordingUi(hwnd);
		ShowCurrentSentence(hwnd);
		if (!g_processing && !g_recorder.IsRecording()) RefreshIdleActionButtons(hwnd);
	}

	void Navigate(HWND hwnd, int delta)
	{
		size_t count = g_books.SentenceCount(g_currentBook, g_currentLesson);
		if (count == 0) return;
		if (!StopAudioBeforeNavigate(hwnd)) return;
		if (delta < 0)
		{
			g_sentenceIndex = (g_sentenceIndex == 0) ? (count - 1) : (g_sentenceIndex - 1);
		}
		else
		{
			g_sentenceIndex = (g_sentenceIndex + 1) % count;
		}
		ClearResultUi(hwnd);
		ClearLastRecordingUi(hwnd);
		ShowCurrentSentence(hwnd);
		if (!g_processing && !g_recorder.IsRecording()) RefreshIdleActionButtons(hwnd);
	}

	void NavigateRandom(HWND hwnd)
	{
		size_t count = g_books.SentenceCount(g_currentBook, g_currentLesson);
		if (count == 0) return;
		if (!StopAudioBeforeNavigate(hwnd)) return;
		size_t next = static_cast<size_t>(std::rand()) % count;
		if (count > 1 && next == g_sentenceIndex)
			next = (next + 1) % count;
		g_sentenceIndex = next;
		ClearResultUi(hwnd);
		ClearLastRecordingUi(hwnd);
		ShowCurrentSentence(hwnd);
		if (!g_processing && !g_recorder.IsRecording()) RefreshIdleActionButtons(hwnd);
	}

	// ---- TTS ------------------------------------------------------------------

	void OnPlayClicked(HWND hwnd)
	{
		(void)hwnd; // SpeakSentence 内部使用 g_mainHwnd
		std::wstring sentence;
		if (g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, sentence))
		{
			SpeakSentence(sentence);
		}
	}

	// ---- 点评文本美化 ---------------------------------------------------------

	void StripInlineMarkdownSymbols(std::wstring& line)
	{
		auto isAsciiAlnum = [](wchar_t c) {
			return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
		};
		std::wstring cleaned;
		cleaned.reserve(line.size());
		for (size_t i = 0; i < line.size();)
		{
			if (line[i] == L'`')
			{
				++i;
				continue;
			}
			if (line[i] == L'*' && i + 1 < line.size() && line[i + 1] == L'*')
			{
				i += 2;
				continue;
			}
			// 保留行首 "* " 列表标记供后续统一成圆点。
			if (line[i] == L'*' && i == 0 && i + 1 < line.size() && line[i + 1] == L' ')
			{
				cleaned.push_back(line[i++]);
				continue;
			}
			// 单个 * 只在像 Markdown 强调符号时去掉（至少一侧紧邻非空白），
			// 保留 "2 * 3"、"a * b"、"2*3" 这类普通算术/文本里的乘号。
			if (line[i] == L'*')
			{
				const bool prevNonSpace = i > 0 && line[i - 1] != L' ' && line[i - 1] != L'\t';
				const bool nextNonSpace = i + 1 < line.size() &&
					line[i + 1] != L' ' && line[i + 1] != L'\t';
				const bool bothAlnum = i > 0 && i + 1 < line.size() &&
					isAsciiAlnum(line[i - 1]) && isAsciiAlnum(line[i + 1]);
				if ((prevNonSpace || nextNonSpace) && !bothAlnum)
				{
					++i;
					continue;
				}
			}
			// 简单 Markdown 链接 [文字](地址) 转为“文字 (地址)”，地址里的括号按配对跳过。
			if (line[i] == L'[')
			{
				const size_t closeLabel = line.find(L']', i + 1);
				if (closeLabel != std::wstring::npos && closeLabel + 1 < line.size() &&
					line[closeLabel + 1] == L'(')
				{
					size_t closeUrl = closeLabel + 2;
					int parenDepth = 0;
					for (; closeUrl < line.size(); ++closeUrl)
					{
						if (line[closeUrl] == L'(') ++parenDepth;
						else if (line[closeUrl] == L')')
						{
							if (parenDepth == 0) break;
							--parenDepth;
						}
					}
					if (closeUrl < line.size() && closeLabel > i + 1 && closeUrl > closeLabel + 2)
					{
						cleaned.append(line, i + 1, closeLabel - i - 1);
						cleaned += L" (";
						cleaned.append(line, closeLabel + 2, closeUrl - closeLabel - 2);
						cleaned += L")";
						i = closeUrl + 1;
						continue;
					}
				}
			}
			cleaned.push_back(line[i++]);
		}
		line.swap(cleaned);
	}

	// 将大模型返回的 Markdown 式文本转换为适合普通编辑框显示的简洁排版。
	std::wstring BeautifyFeedback(const std::wstring& raw)
	{
		std::wstring out;
		out.reserve(raw.size());
		bool first = true;
		size_t pos = 0;
		while (pos <= raw.size())
		{
			size_t nl = raw.find(L'\n', pos);
			if (nl == std::wstring::npos) nl = raw.size();
			std::wstring line = raw.substr(pos, nl - pos);
			pos = nl + 1;

			if (!line.empty() && line.back() == L'\r') line.pop_back();

			size_t b = line.find_first_not_of(L" \t");
			if (b == std::wstring::npos) continue; // 跳过空行
			size_t e = line.find_last_not_of(L" \t");
			line = line.substr(b, e - b + 1);

			// Markdown 标题转为醒目前缀。
			size_t hash = 0;
			while (hash < line.size() && line[hash] == L'#') ++hash;
			if (hash >= 1 && hash <= 6 && hash < line.size() && line[hash] == L' ')
			{
				line = line.substr(hash + 1);
				line = L"■ " + line;
			}

			// 去掉普通编辑框无法渲染的 Markdown 强调/代码符号（保留下划线，避免破坏填空/变量）。
			StripInlineMarkdownSymbols(line);

			// 无序列表符号统一为圆点。
			if (line.rfind(L"- ", 0) == 0 || line.rfind(L"* ", 0) == 0 || line.rfind(L"+ ", 0) == 0)
			{
				line = L"• " + line.substr(2);
			}

			if (!first) out += L"\r\n";
			first = false;
			out += line;
		}
		return out.empty()
			? (raw.find_first_not_of(L" \t\r\n") == std::wstring::npos ? std::wstring() : raw)
			: out;
	}

	// ---- 后台处理 -------------------------------------------------------------

	std::wstring BuildPrompt(const std::wstring& refText, const std::string& evalJson)
	{
		// 评测原始 JSON 来自外部服务，放宽到 8MB 以容纳超长句子的逐词评测数据；
		// 仅在异常超大响应时截断，避免请求体和费用失控。
		constexpr size_t kMaxPromptEvalJsonBytes = 8u * 1024u * 1024u;
		std::string evalJsonForPrompt = evalJson;
		if (evalJsonForPrompt.size() > kMaxPromptEvalJsonBytes)
		{
			size_t cut = kMaxPromptEvalJsonBytes;
			// 截断点不能落在 UTF-8 多字节字符的续字节上，避免转成宽字符时出现替换字符。
			while (cut > 0 && (static_cast<unsigned char>(evalJsonForPrompt[cut]) & 0xC0u) == 0x80u)
				--cut;
			evalJsonForPrompt.resize(cut);
			evalJsonForPrompt += "\n...(评测 JSON 过长，已截断)";
		}
		std::wstring json = nlohmann::utf8_to_wide(evalJsonForPrompt);
		return L"你是专业英语口语老师，正在辅导学生做句子跟读练习。\n"
			L"标准练习句子：【" + refText + L"】\n"
			L"用户口语评测数据JSON：【" + json + L"】\n"
			L"请输出：\n"
			L"1. 本次口语整体评分与简短总结\n"
			L"2. 精准指出错读、漏读、重读问题\n"
			L"3. 发音、连读、语调改进建议\n"
			L"4. 给出更地道的口语表达版本\n"
			L"请使用纯文本输出，不要使用 Markdown 标记（如 #、*、**、`），每项用数字序号开头。\n"
			L"输出简洁、适合英语口语学习，不要废话。";
	}

	constexpr size_t kMaxDisplayWords = 4096;

	std::wstring BuildWordsText(const EvalResult& er)
	{
		if (er.words.empty()) return L"（无逐词数据）";
		std::wstring s;
		for (size_t i = 0; i < er.words.size() && i < kMaxDisplayWords; ++i)
		{
			const EvalWord& w = er.words[i];
			const wchar_t* tag = L"";
			// 新版智聆 MatchTag/Tag 定义：0 匹配，1 新增(多读)，2 缺少(漏读)，3 错读，4 未录入。
			if (w.matchTag == 0) tag = L"正确";
			else if (w.matchTag == 1) tag = L"多读";
			else if (w.matchTag == 2) tag = L"漏读";
			else if (w.matchTag == 3) tag = L"错读";
			else if (w.matchTag == 4) tag = L"未录入";
			wchar_t num[48] = {};
			_snwprintf_s(num, _TRUNCATE, L"%.0f", w.accuracy);
			s += w.word;
			s += L"(";
			s += num;
			if (tag[0])
			{
				s += L"·";
				s += tag;
			}
			s += L") ";
		}
		if (er.words.size() > kMaxDisplayWords) s += L"…";
		return s;
	}

	void PostStatus(HWND hwnd, const std::wstring& text)
	{
		if (!hwnd) return;
		try
		{
			auto* p = new std::wstring(text);
			if (!::PostMessageW(hwnd, WM_APP_STATUS, 0, reinterpret_cast<LPARAM>(p)))
				delete p;
		}
		catch (...)
		{
			// 状态栏更新失败不应中断评测/点评主流程。
		}
	}

	void PostChatResult(HWND hwnd, bool ok, const std::wstring& error, const std::wstring& feedback)
	{
		try
		{
			auto* msg = new ChatFlowResult{ ok, error, feedback };
			if (!::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
			{
				delete msg;
				// 发送失败时退回空消息，至少让 UI 解除 busy 状态。
				::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, 0);
			}
		}
		catch (...)
		{
			::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, 0);
		}
	}

	void PostEvalFailure(HWND hwnd, const std::wstring& error)
	{
		try
		{
			auto* msg = new EvalFlowResult{ false, error };
			if (!::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
			{
				delete msg;
				::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, 0);
			}
		}
		catch (...)
		{
			::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, 0);
		}
	}

	// 预扣额度守卫：正常路径会显式结算并清空；若扣额度后、结算前抛异常，
	// 析构时自动退还，避免 ProcessThread 的异常兜底漏退本地额度。
	struct QuotaGuard
	{
		bool evalHeld = false;
		bool llmHeld = false;
		~QuotaGuard()
		{
			try
			{
				if (evalHeld) RefundEval();
				if (llmHeld) RefundLlm();
			}
			catch (...)
			{
			}
		}
	};

	void ProcessFlow(ProcessParams* p)
	{
		QuotaGuard quota;
		if (p->freeMode)
		{
			// 副模式：自由口语对话（多模态音频，手动开启，默认关闭）
			// 先校验配置，避免配置错误也消耗当日额度。
			if (p->llm.apiKey.empty() || p->llm.model.empty())
			{
				PostChatResult(p->hwnd, false, L"大模型 API Key 或模型名称未配置，请先到“设置”中填写。", L"");
				return;
			}
			if (DetectModelKind(p->llm) != LlmModelKind::Multimodal)
			{
				PostChatResult(p->hwnd, false,
					L"当前配置的模型不是多模态模型，无法进行音频对话。请在设置中将模型类型改为“多模态”，或改用 qwen-omni 等音频模型。", L"");
				return;
			}
			// 先在扣额度前完成录音编码和提示词构造：这两步若因内存不足抛异常，不应消耗额度。
			std::string b64 = base64::encode(p->wav.data(), p->wav.size());
			std::wstring prompt = L"你是英语口语陪练老师。请针对用户刚才说的英语内容进行："
				L"纠音、语法纠错、更地道表达建议，并用简短自然的方式继续对话。"
				L"请先用中文给出简洁点评，再给出英文回复。";
			const QuotaStatus qs = TryConsumeLlm(p->limits.dailyLlmLimit);
			if (qs != QuotaStatus::Ok)
			{
				const wchar_t* msg = qs == QuotaStatus::LimitReached
					? L"今日大模型调用次数已达上限，请明天再试。"
					: L"无法更新每日调用次数统计（SpeakCraft.ini 可能没有写权限），本次对话未发送。";
				PostChatResult(p->hwnd, false, msg, L"");
				return;
			}
			quota.llmHeld = true;
			bool llmRequestAttempted = false;
			try
			{
				PostStatus(p->hwnd, L"正在调用多模态大模型进行口语对话…");
				LlmResult r = AskAudio(p->llm, prompt, b64, p->chatHistory, &llmRequestAttempted);
				if (r.success)
				{
					quota.llmHeld = false; // 本次调用成功，保留已扣额度
					PostChatResult(p->hwnd, true, L"", r.content);
				}
				else
				{
					// 只有确定请求尚未被服务端处理/计费时才退还额度；发出后超时等不确定失败不退，避免突破每日上限。
					quota.llmHeld = false;
					if (!r.mayHaveBeenBilled) RefundLlm();
					PostChatResult(p->hwnd, false, r.error, L"");
				}
			}
			catch (...)
			{
				// 只有已进入网络发送阶段才按可能已计费保守保留额度；本地准备阶段异常应退还额度。
				quota.llmHeld = false;
				if (!llmRequestAttempted) RefundLlm();
				PostChatResult(p->hwnd, false, L"对话请求处理时发生内部异常，请稍后重试。", L"");
			}
			return;
		}

		// 主模式：课文跟读（评测 API + 纯文本大模型点评，极低成本）
		// 与 EvaluateSpeech 内部一致：先去掉手工编辑 INI 残留的首尾空白，再校验纯数字 AppId。
		p->eval.appId = TrimWide(p->eval.appId);
		if (p->eval.secretId.empty() || p->eval.secretKey.empty() || p->eval.appId.empty())
		{
			PostEvalFailure(p->hwnd, L"口语评测的 SecretId / SecretKey / AppId 未配置，请先到“设置”中填写。");
			return;
		}
		const bool appIdNumeric = !p->eval.appId.empty() && std::all_of(p->eval.appId.begin(), p->eval.appId.end(),
			[](wchar_t c) { return c >= L'0' && c <= L'9'; });
		if (!appIdNumeric)
		{
			PostEvalFailure(p->hwnd, L"AppId 格式不正确：应为纯数字的腾讯智聆应用 ID，请在“设置”中检查。");
			return;
		}
		if (p->refText.empty())
		{
			PostEvalFailure(p->hwnd, L"当前没有可评测的句子，请先选择教材和课程。");
			return;
		}
		const QuotaStatus qs = TryConsumeEval(p->limits.dailyEvalLimit);
		if (qs != QuotaStatus::Ok)
		{
			const wchar_t* msg = qs == QuotaStatus::LimitReached
				? L"今日口语评测次数已达上限，请明天再试或到设置中调高上限。"
				: L"无法更新每日口语评测次数统计（SpeakCraft.ini 可能没有写权限），本次评测未发送。";
			PostEvalFailure(p->hwnd, msg);
			return;
		}

		quota.evalHeld = true;
		PostStatus(p->hwnd, L"正在调用口语评测接口…");
		EvalResult er;
		bool evalRequestAttempted = false;
		try
		{
			// EvaluateSpeech 只有在真正进入网络发送阶段时才会把 requestAttempted 置为 true；
			// 若异常发生在本地准备阶段，可以安全退还额度。
			er = EvaluateSpeech(p->eval, p->eval.appId, p->refText, p->wav, &evalRequestAttempted);
		}
		catch (...)
		{
			quota.evalHeld = false;
			if (!evalRequestAttempted)
			{
				RefundEval();
				PostEvalFailure(p->hwnd, L"评测请求处理时发生内部异常，本次额度未扣除，请稍后重试。");
			}
			else
			{
				PostEvalFailure(p->hwnd, L"评测请求处理时发生内部异常，本次额度按可能已计费保留，请稍后重试。");
			}
			return;
		}
		if (!er.success)
		{
			quota.evalHeld = false;
			if (!er.mayHaveBeenBilled) RefundEval();
			PostEvalFailure(p->hwnd, er.error.empty() ? L"评测失败，请稍后重试。" : er.error);
			return;
		}
		quota.evalHeld = false; // 评测成功，保留已扣额度

		// 评测完成，立即把评分推送到界面，不等待大模型点评。
		// 评分推送失败（内存不足等）不能把已成功的评测升级成“评测失败”，只跳过评分显示继续点评。
		try
		{
			auto score = std::make_unique<EvalScoreResult>();
			score->ok = true;
			score->total = er.totalScore;
			score->acc = er.accuracy;
			score->flu = er.fluency;
			score->comp = er.completeness;
			score->wordsText = BuildWordsText(er);
			// 只有点评开关打开、大模型已配置且今日额度仍可用时才真的会进入点评阶段；
			// 额度已满或本地用量统计不可读（TryConsumeLlm 必然失败）时不再先显示“正在等待 AI 教学点评…”。
			score->waitingFeedback = false;
			if (p->llm.feedbackEnabled && !p->llm.apiKey.empty() && !p->llm.model.empty())
			{
				const int llmUsed = GetLlmUsedToday();
				score->waitingFeedback = llmUsed >= 0 && llmUsed < p->limits.dailyLlmLimit;
			}
			if (::PostMessageW(p->hwnd, WM_APP_EVAL_SCORE, 0, reinterpret_cast<LPARAM>(score.get())))
				score.release();
		}
		catch (...)
		{
			try { PostStatus(p->hwnd, L"评分显示内存不足，继续生成 AI 教学点评…"); } catch (...) {}
		}

		std::wstring feedback;
		bool feedbackGenerated = false; // 明确标记是否真正生成了 AI 点评，界面状态文案不再靠字符串前缀猜测
		bool llmRequestAttempted = false;
		try
		{
			if (!p->llm.feedbackEnabled)
			{
				// 用户已关闭 AI 教学点评：不调用大模型，也不消耗额度。
				feedback = L"（已关闭 AI 教学点评，可在“设置”中重新开启。）";
			}
			else if (p->llm.apiKey.empty() || p->llm.model.empty())
			{
				feedback = L"（大模型 API Key 或模型名称未配置，无法生成点评，请查看评分。）";
			}
			else
			{
				const QuotaStatus lqs = TryConsumeLlm(p->limits.dailyLlmLimit);
				if (lqs == QuotaStatus::LimitReached)
				{
					feedback = L"（今日大模型调用次数已达上限，无法生成本次点评，请查看评分。）";
				}
				else if (lqs == QuotaStatus::WriteFailed)
				{
					feedback = L"（无法更新每日大模型调用次数统计，可能 SpeakCraft.ini 没有写权限，本次点评未生成。）";
				}
				else
				{
					quota.llmHeld = true;
					PostStatus(p->hwnd, L"正在生成 AI 教学点评…");
					const std::wstring prompt = BuildPrompt(p->refText, er.rawJson);
					LlmResult lr = AskText(p->llm, prompt, &llmRequestAttempted);
					if (!lr.success)
					{
						quota.llmHeld = false;
						if (!lr.mayHaveBeenBilled) RefundLlm();
						feedback = L"AI 点评失败：" + lr.error;
					}
					else
					{
						quota.llmHeld = false;
						feedback = lr.content;
						feedbackGenerated = true;
					}
				}
			}
		}
		catch (...)
		{
			// 评分已经通过 WM_APP_EVAL_SCORE 推送，点评阶段的异常不能升级成“评测失败”弹窗，
			// 否则界面会同时显示成绩和评测失败。这里转为点评失败文本并正常结束流程。
			if (quota.llmHeld)
			{
				quota.llmHeld = false;
				if (!llmRequestAttempted) RefundLlm();
			}
			feedbackGenerated = false;
			try
			{
				feedback = L"AI 点评生成失败：处理过程发生异常（评分不受影响，请稍后重试）。";
			}
			catch (...) {}
		}

		// 点评生成完毕后单独推送，更新点评区并恢复界面；wParam 表示是否真正生成了点评。
		// 这里已经推送过评分，分配/发送点评消息的异常也必须在本阶段消化，不能冒泡成“评测失败”。
		try
		{
			auto* feedbackMsg = new std::wstring(std::move(feedback));
			if (!::PostMessageW(p->hwnd, WM_APP_EVAL_FEEDBACK, feedbackGenerated ? 1 : 0,
				reinterpret_cast<LPARAM>(feedbackMsg)))
			{
				delete feedbackMsg;
				::PostMessageW(p->hwnd, WM_APP_EVAL_FEEDBACK, 0, 0);
			}
		}
		catch (...)
		{
			::PostMessageW(p->hwnd, WM_APP_EVAL_FEEDBACK, 0, 0);
		}
	}

	unsigned __stdcall ProcessThread(LPVOID lp)
	{
		auto* p = static_cast<ProcessParams*>(lp);
		HWND hwnd = p->hwnd;
		const bool freeMode = p->freeMode;
		try
		{
			ProcessFlow(p);
		}
		catch (const std::exception& e)
		{
			// 后台线程未捕获异常会直接终止进程；这里兜底成一次普通失败消息，保证界面能恢复且内存释放。
			try
			{
				const std::wstring err = L"处理过程发生异常：" + nlohmann::utf8_to_wide(e.what());
				if (freeMode)
				{
					auto* msg = new ChatFlowResult{ false, err, L"" };
					if (!::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
					{
						delete msg;
						::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, 0);
					}
				}
				else
				{
					auto* msg = new EvalFlowResult{ false, err };
					if (!::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
					{
						delete msg;
						::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, 0);
					}
				}
			}
			catch (...)
			{
				// 连错误消息都分配失败时，至少发空消息让界面解除 busy 状态。
				::PostMessageW(hwnd, freeMode ? WM_APP_CHAT_RESULT : WM_APP_EVAL_RESULT, 0, 0);
			}
		}
		catch (...)
		{
			try
			{
				const std::wstring err = L"处理过程发生未知异常，请重试。";
				if (freeMode)
				{
					auto* msg = new ChatFlowResult{ false, err, L"" };
					if (!::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
					{
						delete msg;
						::PostMessageW(hwnd, WM_APP_CHAT_RESULT, 0, 0);
					}
				}
				else
				{
					auto* msg = new EvalFlowResult{ false, err };
					if (!::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, reinterpret_cast<LPARAM>(msg)))
					{
						delete msg;
						::PostMessageW(hwnd, WM_APP_EVAL_RESULT, 0, 0);
					}
				}
			}
			catch (...)
			{
				::PostMessageW(hwnd, freeMode ? WM_APP_CHAT_RESULT : WM_APP_EVAL_RESULT, 0, 0);
			}
		}
		delete p;
		return 0;
	}

	bool HasPlayableRecording()
	{
		return g_lastRecording.size() > 44;
	}

	bool HasRecordableTarget()
	{
		if (g_freeMode) return true;
		std::wstring sentence;
		return g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, sentence) &&
			sentence.find_first_not_of(L" \t\r\n") != std::wstring::npos;
	}

	void RefreshIdleActionButtons(HWND hwnd)
	{
		if (!hwnd) return;
		EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), HasRecordableTarget() ? TRUE : FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), HasPlayableRecording() ? TRUE : FALSE);
		std::wstring sentence;
		const bool hasSentence = g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, sentence) &&
			sentence.find_first_not_of(L" \t\r\n") != std::wstring::npos;
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_BUTTON), hasSentence ? TRUE : FALSE);
	}

	void SetAllMainControls(HWND hwnd, bool enabled)
	{
		static const int kControls[] = {
			IDC_RECORD_BUTTON, IDC_MODE_CHECK, IDC_SETTINGS_BUTTON,
			IDC_BOOK_COMBO, IDC_LESSON_COMBO, IDC_LLM_FEEDBACK_CHECK,
			IDC_PLAY_RECORD_BUTTON, IDC_PREV_BUTTON, IDC_NEXT_BUTTON,
			IDC_RANDOM_BUTTON, IDC_PLAY_BUTTON
		};
		for (int id : kControls)
		{
			if (HWND h = GetDlgItem(hwnd, id)) EnableWindow(h, enabled ? TRUE : FALSE);
		}
	}

	// 空闲状态：全部可操作；无句子/无有效录音时禁用对应按钮，避免录完 45 秒才发现没有评测目标。
	void SetIdleUi(HWND hwnd)
	{
		SetAllMainControls(hwnd, true);
		SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"开始录音 (最长45秒)");
		RefreshIdleActionButtons(hwnd);
		// 自由对话模式必须调用多模态大模型，不受“生成 AI 教学点评”开关控制，因此在该模式下禁用该复选框。
		if (g_freeMode)
		{
			EnableWindow(GetDlgItem(hwnd, IDC_LLM_FEEDBACK_CHECK), FALSE);
		}
	}

	// 处理中：除停止/退出外全部禁用，避免切换句子导致评分与句子错位、以及与后台线程竞争配置。
	void SetBusyUi(HWND hwnd)
	{
		SetAllMainControls(hwnd, false);
	}

	// 录音中：锁定教材导航、设置与朗读，只保留“停止录音”。
	void SetRecordingUi(HWND hwnd)
	{
		SetAllMainControls(hwnd, false);
		EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), TRUE);
		SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"停止录音");
	}

	void StartProcessing(HWND hwnd, std::vector<uint8_t> wav)
	{
		g_processing = true;
		SetBusyUi(hwnd);
		ClearResultUi(hwnd);
		SetStatus(hwnd, L"处理中…");

		ProcessParams* p = nullptr;
		try
		{
			p = new ProcessParams();
			p->hwnd = hwnd;
			p->wav = std::move(wav);
			p->freeMode = g_freeMode;
			p->eval = g_eval;   // 配置快照
			p->llm = g_llm;
			p->limits = g_limits;
			p->chatHistory = g_chatHistory;
			if (!g_freeMode)
			{
				g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, p->refText);
			}
		}
		catch (...)
		{
			// 在 UI 线程拷贝配置/历史或构造参数时内存不足：必须恢复界面，不能让异常逃出对话框过程。
			delete p;
			EndProcessing(hwnd);
			SetStatus(hwnd, L"准备处理任务时内存不足，请稍后重试。");
			return;
		}

		HANDLE hThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, ProcessThread, p, 0, nullptr));
		if (hThread)
		{
			CloseHandle(hThread);
		}
		else
		{
			delete p;
			EndProcessing(hwnd);
			SetStatus(hwnd, L"创建后台处理线程失败，请稍后重试。");
		}
	}

	void EndProcessing(HWND hwnd)
	{
		g_processing = false;
		SetIdleUi(hwnd);
	}

	// ---- 录音按钮 -------------------------------------------------------------

	void FinalizeRecording(HWND hwnd)
	{
		// 录音线程尚未真正退出时不要阻塞 UI 线程，也不要提前允许下一次录音；保留定时器继续轮询等待。
		if (!g_recorder.WaitUntilFinished(0))
		{
			if (!g_recordFinalizeWaiting)
			{
				g_recordFinalizeWaiting = true;
				SetStatus(hwnd, L"录音线程正在收尾，请稍候…");
			}
			return;
		}
		g_recordFinalizeWaiting = false;
		KillTimer(hwnd, kRecordPollTimer);
		g_recordStartTick = 0;
		g_recordStopTick = 0;
		g_recordHangWarned = false;
		SetIdleUi(hwnd);

		std::vector<uint8_t> wav;
		std::wstring err;
		try
		{
			wav = g_recorder.WavData();
			err = g_recorder.LastError();
		}
		catch (...)
		{
			SetStatus(hwnd, L"读取录音结果时内存不足，本次录音作废。");
			return;
		}
		if (!err.empty() || wav.size() <= 44)
		{
			if (!err.empty())
			{
				MessageBoxW(hwnd, err.c_str(), L"录音失败", MB_ICONWARNING);
				SetStatus(hwnd, L"录音失败，请按提示检查麦克风设置。");
			}
			else
			{
				SetStatus(hwnd, L"未录到有效音频，请重试。");
			}
			return;
		}

		// 保存最近一次录音，供“播放录音”使用。
		try
		{
			g_lastRecording = wav;
		}
		catch (...)
		{
			SetStatus(hwnd, L"保存录音时内存不足，本次录音作废。");
			return;
		}
		StartProcessing(hwnd, std::move(wav));
	}

	void OnRecordClicked(HWND hwnd)
	{
		if (g_processing) return;

		if (!g_recorder.IsRecording())
		{
			// 45 秒自动停止后，录音线程可能已经把 m_recording 置 0，但 100ms 定时器还没来得及收尾。
			// 此时点击按钮必须执行 FinalizeRecording，不能直接开始新录音把刚录好的 WAV 覆盖掉。
			if (g_recordStartTick != 0)
			{
				FinalizeRecording(hwnd);
				return;
			}

			if (!HasRecordableTarget())
			{
				SetStatus(hwnd, L"当前没有可评测的句子，请先选择包含句子的教材和课程。");
				return;
			}

			// 开始新录音前，先停止朗读示范和旧录音播放，避免把扬声器声音录进去或声音叠加。
			if (g_speaking || g_speechThread)
			{
				if (!StopSpeaking(hwnd, true))
				{
					SetStatus(hwnd, L"停止朗读超时，请稍后重试。");
					return;
				}
			}
			if (g_playingRecording || g_playThread)
			{
				if (!StopRecordPlayback(hwnd))
				{
					SetStatus(hwnd, L"停止录音播放超时，请稍后重试。");
					return;
				}
			}

			ClearResultUi(hwnd);
			// 先启动轮询定时器。若定时器创建失败，就不启动录音，避免手动停止后界面永远卡在“正在停止”。
			if (::SetTimer(hwnd, kRecordPollTimer, 100, nullptr) == 0)
			{
				MessageBoxW(hwnd, L"无法启动录音轮询定时器，本次录音未开始。", L"录音失败", MB_ICONERROR);
				return;
			}
			if (!g_recorder.Start(45))
			{
				::KillTimer(hwnd, kRecordPollTimer);
				MessageBoxW(hwnd, g_recorder.LastError().c_str(), L"录音失败", MB_ICONERROR);
				return;
			}
			SetRecordingUi(hwnd);
			SetStatus(hwnd, L"录音中… 最长45秒，再次点击结束。");
			g_recordStartTick = ::GetTickCount64();
			g_recordStopTick = 0;
			g_recordHangWarned = false;
			g_recordFinalizeWaiting = false;
		}
		else
		{
			// 停止录音：立即置停止信号，不阻塞 UI 线程。
			// 轮询定时器会在录音线程真正退出后调用 FinalizeRecording。
			g_recorder.Stop();
			g_recordStopTick = ::GetTickCount64();
			g_recordFinalizeWaiting = false;
			SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"正在停止…");
			EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), FALSE);
			SetStatus(hwnd, L"正在停止录音并生成音频…");
			UpdateWindow(hwnd);
		}
	}

	// ---- 主窗口 ---------------------------------------------------------------

	void OnInitMain(HWND hwnd)
	{
		g_mainHwnd = hwnd;

		HICON hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(IDI_APP));
		SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)hIcon);
		SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);

		// 记录初始布局，供窗口缩放时按比例调整控件。
		CaptureMainLayout(hwnd);

		HWND cbBook = GetDlgItem(hwnd, IDC_BOOK_COMBO);
		SendMessageW(cbBook, CB_RESETCONTENT, 0, 0);
		for (int book : g_books.BookNumbers())
		{
			std::wstring label = L"第" + std::to_wstring(book) + L"册";
			LRESULT idx = SendMessageW(cbBook, CB_ADDSTRING, 0, (LPARAM)label.c_str());
			SendMessageW(cbBook, CB_SETITEMDATA, idx, (LPARAM)book);
		}
		SendMessageW(cbBook, CB_SETCURSEL, 0, 0);

		CheckDlgButton(hwnd, IDC_MODE_CHECK, g_freeMode ? BST_CHECKED : BST_UNCHECKED);
		CheckDlgButton(hwnd, IDC_LLM_FEEDBACK_CHECK,
			g_llm.feedbackEnabled ? BST_CHECKED : BST_UNCHECKED);
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, L"AI 教学点评将显示在这里。");
		UpdateUsage(hwnd);

		OnBookChanged(hwnd);
		size_t loadedLessons = g_books.Lessons().size();
		std::wstring ready;
		if (loadedLessons == 0)
		{
			ready = L"未加载到教材。请检查 books 目录后重启；仍可在“设置”中配置密钥后使用朗读示范。";
		}
		else
		{
			ready = L"已加载 " + std::to_wstring(loadedLessons) +
				L" 课。点击“开始录音”跟读，或勾选“自由对话”后自由口语练习。";
		}
		if (!g_books.LoadWarnings().empty())
		{
			const auto& warnings = g_books.LoadWarnings();
			ready += L"\n注意：教材加载有 " + std::to_wstring(warnings.size()) + L" 条警告（" +
				warnings.front() + (warnings.size() > 1 ? L" 等" : L"") + L"），请检查 books 中的 JSON。";
		}
		if (ConfigHasDecryptFailure())
		{
			ready += L"\n注意：部分密钥无法解密（配置可能来自其他 Windows 用户/电脑），请到“设置”重新填写；留空保存不会覆盖原密文。";
		}
		if (ConfigUsageResetFailed())
		{
			ready += L"\n注意：配置目录可能无写入权限，今日用量清零/统计可能无法保存。";
		}
		SetIdleUi(hwnd);
		SetStatus(hwnd, ready.c_str());
	}

	void HandleEvalScore(HWND hwnd, const EvalScoreResult& r)
	{
		if (!r.ok)
		{
			MessageBoxW(hwnd, r.error.c_str(), L"评测失败", MB_ICONWARNING);
			SetStatus(hwnd, L"评测失败，请检查密钥/网络后重试。");
			UpdateUsage(hwnd);
			return;
		}
		wchar_t buf[64] = {};
		_snwprintf_s(buf, _TRUNCATE, L"总分：%.1f", r.total);
		SetDlgItemTextW(hwnd, IDC_SCORE_STATIC, buf);
		_snwprintf_s(buf, _TRUNCATE, L"准确度：%.1f", r.acc);
		SetDlgItemTextW(hwnd, IDC_ACCURACY_STATIC, buf);
		_snwprintf_s(buf, _TRUNCATE, L"流利度：%.1f", r.flu);
		SetDlgItemTextW(hwnd, IDC_FLUENCY_STATIC, buf);
		_snwprintf_s(buf, _TRUNCATE, L"完整度：%.1f", r.comp);
		SetDlgItemTextW(hwnd, IDC_COMPLETION_STATIC, buf);
		SetDlgItemTextW(hwnd, IDC_WORDS_STATIC, r.wordsText.c_str());
		// 评测已成功并扣除了本地额度，先刷新用量显示，不等大模型点评返回。
		UpdateUsage(hwnd);
		SetStatus(hwnd, r.waitingFeedback ? L"评分已生成，正在等待 AI 教学点评…" : L"评分已生成。");
	}

	void HandleEvalFeedback(HWND hwnd, const std::wstring& feedback, bool generated)
	{
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, BeautifyFeedback(feedback).c_str());
		if (generated)
			SetStatus(hwnd, L"完成。点击“朗读示范”可听标准发音。");
		else
			SetStatus(hwnd, L"评测完成（未生成 AI 教学点评）。点击“朗读示范”可听标准发音。");
		UpdateUsage(hwnd);
	}

	std::wstring CapTextForChatHistory(const std::wstring& s)
	{
		constexpr size_t kMaxHistoryChars = 8000;
		if (s.size() <= kMaxHistoryChars) return s;
		size_t cut = kMaxHistoryChars - 1; // 末尾追加省略号后总长度不超过 8000
		if (cut > 0 && s[cut - 1] >= 0xD800 && s[cut - 1] <= 0xDBFF) --cut; // 不拆开 UTF-16 代理对
		std::wstring out = s.substr(0, cut);
		out += L"…";
		return out;
	}

	void HandleChatResult(HWND hwnd, const ChatFlowResult& r)
	{
		if (!r.ok)
		{
			MessageBoxW(hwnd, r.error.c_str(), L"自由对话失败", MB_ICONWARNING);
			SetStatus(hwnd, L"自由对话失败，请检查模型配置。");
			UpdateUsage(hwnd);
			return;
		}
		// 记录助手回复，作为后续轮次的多轮对话上下文（最多保留最近 4 轮，并限制单条长度防止上下文膨胀）。
		g_chatHistory.push_back(CapTextForChatHistory(r.feedback));
		while (g_chatHistory.size() > 4) g_chatHistory.erase(g_chatHistory.begin());
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, BeautifyFeedback(r.feedback).c_str());
		SetStatus(hwnd, L"完成。");
		UpdateUsage(hwnd);
	}

	// 窗口关闭前丢弃已投递但未处理的带堆对象自定义消息，避免线程投递后窗口销毁导致泄漏。
	void DiscardPendingOwnedMessages(HWND hwnd)
	{
		MSG msg{};
		while (::PeekMessageW(&msg, hwnd, WM_APP + 1, WM_APP + 11, PM_REMOVE))
		{
			switch (msg.message)
			{
			case WM_APP_STATUS:
			case WM_APP_EVAL_FEEDBACK:
			case WM_APP_RECORD_PLAY_ERROR:
				delete reinterpret_cast<std::wstring*>(msg.lParam);
				break;
			case WM_APP_EVAL_RESULT:
				delete reinterpret_cast<EvalFlowResult*>(msg.lParam);
				break;
			case WM_APP_CHAT_RESULT:
				delete reinterpret_cast<ChatFlowResult*>(msg.lParam);
				break;
			case WM_APP_EVAL_SCORE:
				delete reinterpret_cast<EvalScoreResult*>(msg.lParam);
				break;
			case WM_APP_SPEECH_ERROR:
				delete reinterpret_cast<SpeechErrorMsg*>(msg.lParam);
				break;
			default:
				break; // SPEECH_DONE / RECORD_PLAY_DONE / SPEECH_STOPPED / RECORD_PLAY_STOPPED 无堆对象
			}
		}
	}

	INT_PTR CALLBACK MainDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		switch (msg)
		{
		case WM_INITDIALOG:
			try
			{
				OnInitMain(hwnd);
			}
			catch (...)
			{
				SetStatus(hwnd, L"界面初始化时发生内存不足等异常，请重启 SpeakCraft。");
			}
			return TRUE;

		case WM_SIZE:
			if (wp != SIZE_MINIMIZED)
			{
				ApplyMainLayout(hwnd, LOWORD(lp), HIWORD(lp));
			}
			return TRUE;

		case WM_DPICHANGED: {
			// Per-Monitor V2 下窗口跨显示器/系统缩放变化时，按系统建议矩形迁移；
			// 随后的 WM_SIZE 会按新客户区与初始布局的比例重新缩放控件和字体。
			auto* suggested = reinterpret_cast<const RECT*>(lp);
			// 跨显示器 DPI 变化时同步换算最小窗口尺寸，避免高 DPI 屏上仍沿用低 DPI 的最小像素尺寸。
			const UINT newDpi = HIWORD(wp);
			if (newDpi != 0 && g_baseMinTrackSize.x > 0 && g_baseMinTrackSize.y > 0)
			{
				g_minTrackSize.x = ::MulDiv(g_baseMinTrackSize.x, static_cast<int>(newDpi), static_cast<int>(g_initialDpi));
				g_minTrackSize.y = ::MulDiv(g_baseMinTrackSize.y, static_cast<int>(newDpi), static_cast<int>(g_initialDpi));
			}
			if (suggested)
			{
				SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
					suggested->right - suggested->left, suggested->bottom - suggested->top,
					SWP_NOZORDER | SWP_NOACTIVATE);
			}
			return TRUE;
		}

		case WM_GETMINMAXINFO:
			if (g_minTrackSize.x > 0 && g_minTrackSize.y > 0)
			{
				auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
				mmi->ptMinTrackSize.x = g_minTrackSize.x;
				mmi->ptMinTrackSize.y = g_minTrackSize.y;
			}
			return TRUE;

		case WM_TIMER:
			if (wp == kRecordPollTimer)
			{
				// 录音线程已退出（手动停止或45秒自动停止）则收尾；若长时间仍卡在录音状态，给出明确提示而不是无限等待。
				if (!g_recorder.IsRecording())
				{
					FinalizeRecording(hwnd);
				}
				else if (!g_recordHangWarned)
				{
					const ULONGLONG now = ::GetTickCount64();
					const bool stopTimeout = g_recordStopTick != 0 && now - g_recordStopTick > 10000;
					const bool autoStopTimeout = g_recordStartTick != 0 && now - g_recordStartTick > 55000;
					if (stopTimeout || autoStopTimeout)
					{
						g_recordHangWarned = true;
						SetStatus(hwnd, L"录音线程长时间未响应（麦克风驱动可能卡住）。请关闭程序；关闭时会询问是否强制退出。");
					}
				}
			}
			return TRUE;

		case WM_COMMAND: {
			int id = LOWORD(wp);
			int code = HIWORD(wp);
			try
			{
			if (id == IDCANCEL)
			{
				// Esc / 关闭类命令走与标题栏关闭相同的清理与“处理中禁止退出”逻辑。
				SendMessageW(hwnd, WM_CLOSE, 0, 0);
			}
			else if (id == IDC_BOOK_COMBO && code == CBN_SELCHANGE)
			{
				OnBookChanged(hwnd);
			}
			else if (id == IDC_LESSON_COMBO && code == CBN_SELCHANGE)
			{
				OnLessonChanged(hwnd);
			}
			else if (id == IDC_PREV_BUTTON)
			{
				Navigate(hwnd, -1);
			}
			else if (id == IDC_NEXT_BUTTON)
			{
				Navigate(hwnd, +1);
			}
			else if (id == IDC_RANDOM_BUTTON)
			{
				NavigateRandom(hwnd);
			}
			else if (id == IDC_RECORD_BUTTON)
			{
				OnRecordClicked(hwnd);
			}
			else if (id == IDC_PLAY_BUTTON)
			{
				OnPlayClicked(hwnd);
			}
			else if (id == IDC_PLAY_RECORD_BUTTON)
			{
				TogglePlayRecording(hwnd);
			}
			else if (id == IDC_MODE_CHECK)
			{
				if (!StopAudioBeforeNavigate(hwnd))
				{
					// 停止超时：恢复模式复选框到切换前的状态，避免界面与 g_freeMode 不一致。
					CheckDlgButton(hwnd, IDC_MODE_CHECK, g_freeMode ? BST_CHECKED : BST_UNCHECKED);
					return TRUE;
				}
				g_freeMode = (IsDlgButtonChecked(hwnd, IDC_MODE_CHECK) == BST_CHECKED);
				// 切换模式时开启一段新的对话，避免沿用旧模式的上下文。
				ClearResultUi(hwnd);
				ClearLastRecordingUi(hwnd);
				g_chatHistory.clear();
				RefreshIdleActionButtons(hwnd);
				EnableWindow(GetDlgItem(hwnd, IDC_LLM_FEEDBACK_CHECK), g_freeMode ? FALSE : TRUE);
				if (g_freeMode)
				{
					SetStatus(hwnd, L"自由对话模式已开启：使用多模态音频，费用较高，请注意用量；“生成 AI 教学点评”开关仅用于跟读模式。");
				}
				else
				{
					SetStatus(hwnd, L"已切回课文跟读模式（默认，极低费用）。");
				}
			}
			else if (id == IDC_LLM_FEEDBACK_CHECK)
			{
				const bool wantEnabled =
					(IsDlgButtonChecked(hwnd, IDC_LLM_FEEDBACK_CHECK) == BST_CHECKED);
				LlmConfig candidate = g_llm;
				candidate.feedbackEnabled = wantEnabled;
				const bool saved = SaveConfig(g_eval, candidate, g_limits);
				if (!saved)
				{
					// 与设置对话框保持一致：保存失败不提交内存配置，并把复选框恢复原状。
					CheckDlgButton(hwnd, IDC_LLM_FEEDBACK_CHECK,
						g_llm.feedbackEnabled ? BST_CHECKED : BST_UNCHECKED);
					std::wstring failMsg = L"设置写入失败：exe 所在目录可能没有写权限或配置文件正被占用，本次更改未生效。";
					if (ConfigReadonlyRestoreFailed())
					{
						failMsg += L"\n注意：保存重试期间曾临时取消 SpeakCraft.ini 的只读属性，但保存失败后恢复只读属性也失败了，请手动检查该文件的属性。";
					}
					SetStatus(hwnd, failMsg);
				}
				else
				{
					g_llm.feedbackEnabled = wantEnabled;
					if (ConfigReadonlyRestoreFailed())
					{
						// 设置已写入但只读属性恢复失败：必须明确告知，避免用户以为文件属性没有变化。
						MessageBoxW(hwnd, L"设置已保存，但恢复 SpeakCraft.ini 的只读属性失败，请手动检查该文件的属性。", L"提示", MB_ICONWARNING);
					}
					if (g_llm.feedbackEnabled)
					{
						SetStatus(hwnd, L"已开启 AI 教学点评：评测后自动生成点评。");
					}
					else
					{
						SetStatus(hwnd, L"已关闭 AI 教学点评：评测后仅显示评分。");
					}
				}
			}
			else if (id == IDC_SETTINGS_BUTTON)
			{
				DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_SETTINGS_DIALOG), hwnd,
					SettingsDlgProc, 0);
				UpdateUsage(hwnd);
			}
			}
			catch (...)
			{
				SetStatus(hwnd, L"界面操作时发生内存不足等内部异常，请稍后重试。");
			}
			return TRUE;
		}

		case WM_APP_STATUS: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			if (s)
			{
				// 统一走 SetStatus：与其它状态更新一样清掉 g_speechOwnsStatus，保持状态归属语义一致。
				SetStatus(hwnd, *s);
				delete s;
			}
			return TRUE;
		}
		case WM_APP_SPEECH_STOPPED: {
			// 停止操作等待超时后，线程真正退出时发出的补偿通知：即使 StopSpeaking 没等到，
			// 也能自动把按钮和 g_speaking 复位，避免界面永久卡在“停止朗读”。
			if (!g_speaking || static_cast<unsigned>(wp) != g_speechGeneration.load()) return TRUE;
			WaitAndReleaseHandle(g_speechThread, kThreadRecycleWaitMs);
			g_speaking = false;
			g_speechOwnsStatus = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
			if (!g_processing && !g_recorder.IsRecording())
			{
				SetStatus(hwnd, L"已停止朗读。");
			}
			return TRUE;
		}
		case WM_APP_SPEECH_DONE: {
			// 手动停止后或上一轮线程的延迟通知：generation 不匹配或当前未在朗读则忽略。
			if (!g_speaking || static_cast<unsigned>(wp) != g_speechGeneration.load()) return TRUE;
			WaitAndReleaseHandle(g_speechThread, kThreadRecycleWaitMs);
			g_speaking = false;
			// 只有当状态栏仍是“正在准备朗读示范…”时，才在自然结束后把它改成完成提示；
			// 若朗读期间状态栏已被评测/对话等其它流程更新，则保留那些更重要的文字。
			const bool ownsStatus = g_speechOwnsStatus;
			g_speechOwnsStatus = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
			if (ownsStatus && !g_processing && !g_recorder.IsRecording())
			{
				SetStatus(hwnd, L"完成。点击“朗读示范”可听标准发音。");
			}
			return TRUE;
		}
		case WM_APP_SPEECH_ERROR: {
			auto* m = reinterpret_cast<SpeechErrorMsg*>(lp);
			if (!g_speaking || static_cast<unsigned>(wp) != g_speechGeneration.load())
			{
				// 已经手动停止或已开始新一轮朗读：旧线程的错误消息不应覆盖当前状态。
				delete m;
				return TRUE;
			}
			WaitAndReleaseHandle(g_speechThread, kThreadRecycleWaitMs);
			g_speaking = false;
			g_speechOwnsStatus = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
			SetStatus(hwnd, m ? m->text : L"朗读失败：无法显示详细错误。");
			delete m;
			return TRUE;
		}
		case WM_APP_RECORD_PLAY_DONE:
			if (!g_playingRecording || static_cast<unsigned>(wp) != g_playGeneration.load()) return TRUE;
			// 播放自然结束或停止请求恰好与自然结束同时发生：复位按钮和状态。
			WaitAndReleaseHandle(g_playThread, kThreadRecycleWaitMs);
			g_playingRecording = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
			SetStatus(hwnd, g_playStopRequested ? L"已停止播放录音。" : L"录音播放完成。");
			return TRUE;
		case WM_APP_RECORD_PLAY_STOPPED:
			// StopRecordPlayback 等待超时后线程真正退出时发出的补偿通知：即使状态栏/按钮还停在
			// “停止播放”，也要自动复位，避免永久卡住或需要再点一次。
			if (!g_playingRecording || static_cast<unsigned>(wp) != g_playGeneration.load()) return TRUE;
			WaitAndReleaseHandle(g_playThread, kThreadRecycleWaitMs);
			g_playingRecording = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
			if (!g_processing && !g_recorder.IsRecording())
			{
				SetStatus(hwnd, L"已停止播放录音。");
			}
			return TRUE;
		case WM_APP_RECORD_PLAY_ERROR: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			if (!g_playingRecording || static_cast<unsigned>(wp) != g_playGeneration.load())
			{
				delete s;
				return TRUE;
			}
			WaitAndReleaseHandle(g_playThread, kThreadRecycleWaitMs);
			g_playingRecording = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
			if (s)
			{
				SetStatus(hwnd, *s);
				delete s;
			}
			else
			{
				SetStatus(hwnd, L"播放录音失败。");
			}
			return TRUE;
		}
		case WM_APP_EVAL_RESULT: {
			// 评测失败或前置校验失败。
			auto* r = reinterpret_cast<EvalFlowResult*>(lp);
			if (r)
			{
				MessageBoxW(hwnd, r->error.c_str(), L"评测失败", MB_ICONWARNING);
				SetStatus(hwnd, L"评测失败，请检查密钥/网络后重试。");
				delete r;
			}
			else
			{
				SetStatus(hwnd, L"评测失败，请重试。");
			}
			UpdateUsage(hwnd);
			EndProcessing(hwnd);
			return TRUE;
		}
		case WM_APP_EVAL_SCORE: {
			// 即评即输：评测完成后立即显示分数，不等待大模型点评。
			auto* r = reinterpret_cast<EvalScoreResult*>(lp);
			if (r)
			{
				try
				{
					HandleEvalScore(hwnd, *r);
				}
				catch (...)
				{
					SetStatus(hwnd, L"评分显示时发生内部异常。");
					UpdateUsage(hwnd);
				}
				delete r;
			}
			return TRUE;
		}
		case WM_APP_EVAL_FEEDBACK: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			try
			{
				if (s)
				{
					HandleEvalFeedback(hwnd, *s, wp != 0);
					delete s;
					s = nullptr;
				}
				else
				{
					// 点评消息本身分配失败（极端内存不足）：评分已显示，这里只补一条说明并复位界面。
					SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, L"AI 点评生成失败：内存不足，请稍后重试。");
					SetStatus(hwnd, L"评测完成（未生成 AI 教学点评）。点击“朗读示范”可听标准发音。");
					UpdateUsage(hwnd);
				}
			}
			catch (...)
			{
				delete s;
				SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, L"AI 点评显示失败：内存不足，请稍后重试。");
				SetStatus(hwnd, L"评测完成，但点评显示失败。");
				UpdateUsage(hwnd);
			}
			EndProcessing(hwnd);
			return TRUE;
		}
		case WM_APP_CHAT_RESULT: {
			auto* r = reinterpret_cast<ChatFlowResult*>(lp);
			try
			{
				if (r)
				{
					HandleChatResult(hwnd, *r);
					delete r;
					r = nullptr;
				}
				else
				{
					SetStatus(hwnd, L"自由对话处理失败，请重试。");
					UpdateUsage(hwnd);
				}
			}
			catch (...)
			{
				delete r;
				SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, L"自由对话结果显示失败：内存不足，请稍后重试。");
				SetStatus(hwnd, L"自由对话完成，但结果显示失败。");
				UpdateUsage(hwnd);
			}
			EndProcessing(hwnd);
			return TRUE;
		}

		case WM_CLOSE:
			if (g_processing)
			{
				MessageBoxW(hwnd, L"后台处理尚未完成，请等待本次评测结束后再关闭。", L"SpeakCraft", MB_ICONINFORMATION);
				return TRUE;
			}
			if (!StopRecordPlayback(hwnd))
			{
				const int answer = MessageBoxW(hwnd,
					L"录音播放线程仍在收尾（音频设备可能卡住）。\n是否强制退出 SpeakCraft？",
					L"SpeakCraft", MB_ICONWARNING | MB_YESNO);
				if (answer == IDYES)
				{
					::ExitProcess(0);
				}
				return TRUE;
			}
			if (!StopSpeaking(hwnd, false))
			{
				const int answer = MessageBoxW(hwnd,
					L"朗读播放线程仍在收尾（语音合成或音频设备可能卡住）。\n是否强制退出 SpeakCraft？",
					L"SpeakCraft", MB_ICONWARNING | MB_YESNO);
				if (answer == IDYES)
				{
					::ExitProcess(0);
				}
				return TRUE;
			}
			if (g_recorder.IsRecording() || g_recordStartTick != 0 || g_recordStopTick != 0)
			{
				if (g_recorder.IsRecording()) g_recorder.Stop();
				if (!g_recorder.WaitUntilFinished(3000))
				{
					const int answer = MessageBoxW(hwnd,
						L"录音线程仍未退出（麦克风驱动可能卡住）。\n是否强制退出 SpeakCraft？强制退出不会保存未完成的录音。",
						L"SpeakCraft", MB_ICONWARNING | MB_YESNO);
					if (answer == IDYES)
					{
						::ExitProcess(0); // 卡死时正常析构无法安全回收线程，只能结束整个进程
					}
					return TRUE;
				}
			}
			KillTimer(hwnd, kRecordPollTimer);
			DiscardPendingOwnedMessages(hwnd);
			EndDialog(hwnd, 0);
			return TRUE;
		}
		return FALSE;
	}

	// ---- 设置对话框 -----------------------------------------------------------

	std::wstring TrimWide(const std::wstring& s)
	{
		size_t b = 0, e = s.size();
		while (b < e && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n')) ++b;
		while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n')) --e;
		return s.substr(b, e - b);
	}

	bool SaveSettings(HWND hwnd)
	{
		// 先在局部副本上收集并保存，全部完成后再一次性提交到全局状态；
		// 避免读取控件/保存配置途中抛异常时把全局配置改到一半、用户点取消也无法回滚。
		EvalConfig eval = g_eval;
		LlmConfig llm = g_llm;
		Limits limits = g_limits;

		auto readTrim = [&](int id) -> std::wstring {
			HWND ctl = GetDlgItem(hwnd, id);
			if (!ctl) return L"";
			const int len = ::GetWindowTextLengthW(ctl);
			if (len <= 0) return L"";
			std::wstring text(static_cast<size_t>(len) + 1, L'\0');
			const int copied = ::GetWindowTextW(ctl, text.data(), len + 1);
			if (copied <= 0) return L"";
			text.resize(static_cast<size_t>(copied));
			return TrimWide(text);
		};

		eval.secretId = readTrim(IDC_EVAL_KEY_EDIT);
		eval.secretKey = readTrim(IDC_EVAL_SECRET_EDIT);
		eval.appId = readTrim(IDC_EVAL_APPID_EDIT);
		eval.endpoint = readTrim(IDC_EVAL_ENDPOINT_EDIT);
		if (eval.endpoint.empty()) eval.endpoint = L"soe.cloud.tencent.com";

		llm.apiKey = readTrim(IDC_LLM_KEY_EDIT);
		llm.endpoint = readTrim(IDC_LLM_ENDPOINT_EDIT);
		if (llm.endpoint.empty())
		{
			llm.endpoint = L"https://dashscope.aliyuncs.com/compatible-mode/v1/chat/completions";
		}
		llm.model = readTrim(IDC_LLM_MODEL_EDIT);
		if (llm.model.empty()) llm.model = L"qwen-omni-flash";

		LRESULT idx = SendDlgItemMessageW(hwnd, IDC_LLM_MODELTYPE_COMBO, CB_GETCURSEL, 0, 0);
		if (idx != CB_ERR)
		{
			auto data = SendDlgItemMessageW(hwnd, IDC_LLM_MODELTYPE_COMBO, CB_GETITEMDATA, idx, 0);
			if (data && data != CB_ERR) llm.modelType = reinterpret_cast<const wchar_t*>(data);
		}

		// 评测与大模型超时分别配置；范围与底层/加载配置保持一致（评测 30~300 秒，大模型 60~300 秒）。
		// 非法、空值、负数或溢出输入明确提示并停留在设置窗口，不再静默替换成默认值。
		auto readIntInRange = [&](int id, const wchar_t* label, UINT minVal, UINT maxVal, UINT& out) -> bool {
			BOOL translated = FALSE;
			const UINT raw = GetDlgItemInt(hwnd, id, &translated, FALSE);
			if (translated && raw >= minVal && raw <= maxVal) {
				out = raw;
				return true;
			}
			std::wstring msg = std::wstring(label) + L"必须是 " + std::to_wstring(minVal) +
				L" 到 " + std::to_wstring(maxVal) + L" 之间的整数，请修改后重试。";
			MessageBoxW(hwnd, msg.c_str(), L"输入不合法", MB_ICONWARNING);
			HWND ctl = GetDlgItem(hwnd, id);
			if (ctl) {
				SetFocus(ctl);
				SendMessageW(ctl, EM_SETSEL, 0, -1);
			}
			return false;
		};

		UINT evalTimeoutSec = 0, llmTimeoutSec = 0;
		UINT evalLimit = 0, llmLimit = 0;
		if (!readIntInRange(IDC_EVAL_TIMEOUT_EDIT, L"评测超时（秒）", 30, 300, evalTimeoutSec)) return false;
		if (!readIntInRange(IDC_LLM_TIMEOUT_EDIT, L"大模型超时（秒）", 60, 300, llmTimeoutSec)) return false;
		if (!readIntInRange(IDC_EVAL_LIMIT_EDIT, L"评测每日上限", 1, 10000, evalLimit)) return false;
		if (!readIntInRange(IDC_LLM_LIMIT_EDIT, L"大模型每日上限", 1, 10000, llmLimit)) return false;
		eval.timeoutMs = static_cast<int>(evalTimeoutSec * 1000u);
		llm.timeoutMs = static_cast<int>(llmTimeoutSec * 1000u);
		limits.dailyEvalLimit = static_cast<int>(evalLimit);
		limits.dailyLlmLimit = static_cast<int>(llmLimit);

		const bool saved = SaveConfig(eval, llm, limits);
		if (saved)
		{
			g_eval = std::move(eval);
			g_llm = std::move(llm);
			g_limits = limits;
			if (ConfigReadonlyRestoreFailed())
			{
				MessageBoxW(hwnd, L"设置已保存，但恢复 SpeakCraft.ini 的只读属性失败，请检查文件权限。", L"提示", MB_ICONWARNING);
			}
			else if (ConfigHasDecryptFailure())
			{
				MessageBoxW(hwnd, L"其余设置已保存；无法解密的旧密钥仍保留原密文，请重新填写对应密钥。", L"提示", MB_ICONINFORMATION);
			}
			else
			{
				MessageBoxW(hwnd, L"设置已保存到 exe 同级目录 SpeakCraft.ini", L"提示", MB_OK);
			}
			return true;
		}

		// 保存失败时不提交内存配置，也不关闭设置窗口，保留用户刚输入的内容以便重试。
		std::wstring failMsg = L"设置写入 SpeakCraft.ini 失败：exe 所在目录可能没有写权限、配置文件正被占用、磁盘写入失败，或密钥加密失败（加密失败时不会降级为明文写入）。\n本次设置未应用，正式配置文件保持原样；请关闭占用程序或检查写入权限后重试。";
		if (ConfigReadonlyRestoreFailed())
		{
			failMsg += L"\n注意：保存重试期间曾临时取消 SpeakCraft.ini 的只读属性，但保存失败后恢复只读属性也失败了，请手动检查该文件的属性。";
		}
		MessageBoxW(hwnd, failMsg.c_str(), L"提示", MB_ICONWARNING);
		return false;
	}

	INT_PTR CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		(void)lp;
		switch (msg)
		{
		case WM_INITDIALOG: {
			try
			{
			SetDlgItemTextW(hwnd, IDC_EVAL_KEY_EDIT, g_eval.secretId.c_str());
			SetDlgItemTextW(hwnd, IDC_EVAL_SECRET_EDIT, g_eval.secretKey.c_str());
			SetDlgItemTextW(hwnd, IDC_EVAL_APPID_EDIT, g_eval.appId.c_str());
			SetDlgItemTextW(hwnd, IDC_EVAL_ENDPOINT_EDIT, g_eval.endpoint.c_str());

			SetDlgItemTextW(hwnd, IDC_LLM_KEY_EDIT, g_llm.apiKey.c_str());
			SetDlgItemTextW(hwnd, IDC_LLM_ENDPOINT_EDIT, g_llm.endpoint.c_str());
			SetDlgItemTextW(hwnd, IDC_LLM_MODEL_EDIT, g_llm.model.c_str());

			HWND cb = GetDlgItem(hwnd, IDC_LLM_MODELTYPE_COMBO);
			const wchar_t* labels[] = { L"auto (自动检测)", L"text (纯文本)", L"multimodal (多模态)" };
			const wchar_t* values[] = { L"auto", L"text", L"multimodal" };
			// 手工编辑的 INI 可能出现大小写或首尾空白（如 "Text"），回显时按运行期同样的规则归一化。
			std::wstring currentType = TrimWide(g_llm.modelType);
			for (auto& ch : currentType)
			{
				if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
			}
			int sel = 0;
			for (int i = 0; i < 3; ++i)
			{
				LRESULT itemIdx = SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)labels[i]);
				SendMessageW(cb, CB_SETITEMDATA, itemIdx, (LPARAM)values[i]);
				if (currentType == values[i]) sel = i;
			}
			SendMessageW(cb, CB_SETCURSEL, sel, 0);

			SetDlgItemInt(hwnd, IDC_EVAL_LIMIT_EDIT, g_limits.dailyEvalLimit, FALSE);
			SetDlgItemInt(hwnd, IDC_LLM_LIMIT_EDIT, g_limits.dailyLlmLimit, FALSE);
			SetDlgItemInt(hwnd, IDC_EVAL_TIMEOUT_EDIT, g_eval.timeoutMs / 1000, FALSE);
			SetDlgItemInt(hwnd, IDC_LLM_TIMEOUT_EDIT, g_llm.timeoutMs / 1000, FALSE);
			std::wstring usage = GetUsageText(g_limits);
			if (ConfigHasDecryptFailure())
			{
				usage = L"部分密钥无法解密，请重新填写；留空保存不会覆盖原密文。\r\n" + usage;
			}
			SetDlgItemTextW(hwnd, IDC_USAGE_SETTINGS_STATIC, usage.c_str());
			}
			catch (...)
			{
				SetDlgItemTextW(hwnd, IDC_USAGE_SETTINGS_STATIC, L"读取用量失败（内存不足或内部异常）。");
			}
			return TRUE;
		}

		case WM_COMMAND: {
			int id = LOWORD(wp);
			if (id == IDC_SAVE_BUTTON)
			{
				try
				{
					if (SaveSettings(hwnd)) EndDialog(hwnd, 0);
				}
				catch (...)
				{
					MessageBoxW(hwnd, L"保存设置时发生内存不足等异常，请稍后重试。", L"SpeakCraft", MB_ICONWARNING);
				}
			}
			else if (id == IDC_CANCEL_BUTTON || id == IDCANCEL)
			{
				EndDialog(hwnd, 0);
			}
			return TRUE;
		}
		}
		return FALSE;
	}

	// ---- 教材目录搜索（兼容多种运行位置） --------------------------------------

	std::wstring GetCurrentDir()
	{
		DWORD size = MAX_PATH;
		for (;;)
		{
			std::wstring cwd(size, L'\0');
			const DWORD n = ::GetCurrentDirectoryW(size, cwd.data());
			if (n == 0) return L"";
			if (n < size)
			{
				cwd.resize(n);
				return cwd;
			}
			if (size >= 32768)
			{
				cwd.resize(size - 1);
				return cwd;
			}
			size = (std::min)(size * 2, static_cast<DWORD>(32768));
		}
	}

	std::wstring JoinPath(const std::wstring& dir, const wchar_t* sub)
	{
		std::wstring path = dir;
		if (!path.empty() && path.back() != L'\\') path += L'\\';
		path += sub;
		return path;
	}

	std::wstring ParentDir(const std::wstring& dir)
	{
		std::wstring path = dir;
		while (!path.empty() && path.back() == L'\\') path.pop_back();
		size_t pos = path.find_last_of(L'\\');
		if (pos == std::wstring::npos) return L"";
		if (pos == 2 && path.size() > 2 && path[1] == L':') return path.substr(0, 3); // 盘符根目录
		return path.substr(0, pos);
	}

	bool DirHasJson(const std::wstring& dir)
	{
		std::wstring pattern = JoinPath(dir, L"*.json");
		WIN32_FIND_DATAW fd = {};
		HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &fd);
		if (hFind == INVALID_HANDLE_VALUE) return false;
		bool found = false;
		do
		{
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			{
				found = true;
				break;
			}
		} while (::FindNextFileW(hFind, &fd));
		::FindClose(hFind);
		return found;
	}

	std::vector<std::wstring> BuildBookCandidates()
	{
		std::vector<std::wstring> candidates;
		auto addUnique = [&](const std::wstring& dir) {
			if (dir.empty()) return;
			for (const auto& d : candidates)
			{
				if (d == dir) return;
			}
			candidates.push_back(dir);
			};

		std::wstring exeDir = GetExeDir();
		std::wstring cwd = GetCurrentDir();

		// 1. exe 同级 /books（发布形态）
		addUnique(JoinPath(exeDir, L"books"));
		// 2. 当前工作目录 /books（VS 调试形态）
		addUnique(JoinPath(cwd, L"books"));

		// 3. exe 向上回溯若干级（x64\Debug -> 项目目录）
		std::wstring up = exeDir;
		for (int i = 0; i < 5; ++i)
		{
			up = ParentDir(up);
			if (up.empty()) break;
			addUnique(JoinPath(up, L"books"));
		}

		// 4. 工作目录向上回溯若干级
		up = cwd;
		for (int i = 0; i < 5; ++i)
		{
			up = ParentDir(up);
			if (up.empty()) break;
			addUnique(JoinPath(up, L"books"));
		}

		// 5. exe 目录与工作目录本身（允许 json 直接平铺）
		addUnique(exeDir);
		addUnique(cwd);
		return candidates;
	}

	std::wstring TryLoadBooks()
	{
		try
		{
			std::wstring foundDir;
			std::vector<std::wstring> candidates = BuildBookCandidates();
			// LoadFromDirectory 每次开头都会清空警告；下一次尝试前先把上一轮留下的警告暂存下来，
			// 循环结束后统一并回 g_books，避免跨候选目录回退时早期目录里的损坏文件提示丢失。
			std::vector<std::wstring> earlierWarnings;

			for (const auto& dir : candidates)
			{
				if (!DirHasJson(dir)) continue;
				const auto& previousWarnings = g_books.LoadWarnings();
				earlierWarnings.insert(earlierWarnings.end(), previousWarnings.begin(), previousWarnings.end());
				if (g_books.LoadFromDirectory(dir))
				{
					foundDir = dir;
					break;
				}
			}
			if (!earlierWarnings.empty())
			{
				g_books.AppendLoadWarnings(earlierWarnings);
			}
			return foundDir;
		}
		catch (...)
		{
			return L"";
		}
	}

} // namespace

// ---- 程序入口 -------------------------------------------------------------

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE hPrevInstance,
	_In_ PWSTR pCmdLine, _In_ int nCmdShow)
{
	(void)hPrevInstance;
	(void)pCmdLine;
	(void)nCmdShow;

	g_hInst = hInstance;

	// 在创建任何窗口前声明 Per-Monitor V2 DPI 感知，避免高分屏和多显示器不同缩放下文字模糊。
	// 旧系统不支持该 API 时回退到 system-aware。
	if (!::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
	{
		::SetProcessDPIAware();
	}

	std::srand(static_cast<unsigned>(::GetTickCount64()));

	HRESULT hrCom = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	(void)hrCom;

	INITCOMMONCONTROLSEX icc = {};
	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
	::InitCommonControlsEx(&icc);

	try { LoadConfig(g_eval, g_llm, g_limits); } catch (...) {}

	// 教材路径：自动搜索多个候选目录（exe 同级 /books、VS 调试工作目录、项目目录等）
	std::wstring loadedDir;
	try { loadedDir = TryLoadBooks(); } catch (...) {}
	(void)loadedDir;

	if (g_books.Lessons().empty())
	{
		try
		{
			std::wstring msg = L"未找到或无法解析教材文件。\n\n";
			msg += L"程序已尝试搜索以下目录：\n";
			for (const auto& dir : BuildBookCandidates())
			{
				msg += L" " + dir + L"\n";
			}
			msg += L"\n请将标准 JSON 教材放入以上任一目录的 books 文件夹中，\n"
				L"例如 books\\new_concept_1.json。\n\n"
				L"注意：JSON 文件编码必须为 UTF-8（可带 BOM）或 UTF-16。";
			MessageBoxW(nullptr, msg.c_str(), L"SpeakCraft - 教材加载失败", MB_ICONWARNING);
		}
		catch (...)
		{
			MessageBoxW(nullptr, L"未找到或无法解析教材文件，且展示搜索路径时内存不足。", L"SpeakCraft - 教材加载失败", MB_ICONWARNING);
		}
	}

	const INT_PTR mainDialogResult = DialogBoxParamW(
		hInstance, MAKEINTRESOURCEW(IDD_MAIN_DIALOG), nullptr, MainDlgProc, 0);
	if (mainDialogResult == -1)
	{
		wchar_t msg[160] = {};
		_snwprintf_s(msg, _TRUNCATE,
			L"无法创建 SpeakCraft 主窗口（错误码 %lu）。",
			static_cast<unsigned long>(::GetLastError()));
		MessageBoxW(nullptr, msg, L"SpeakCraft", MB_ICONERROR);
	}

	StopRecordPlayback(nullptr);
	if (g_playThread) WaitAndReleaseHandle(g_playThread, 10000);
	if (g_playStopEvent && !g_playThread)
	{
		::CloseHandle(g_playStopEvent);
		g_playStopEvent = nullptr;
	}
	if (g_recorder.IsRecording()) g_recorder.Stop();
	// 即使录制状态位已清零，线程也可能正在生成 WAV/收尾；统一等它退出，避免析构时强杀线程。
	if (g_recorder.IsRecording() || g_recordStartTick != 0 || g_recordStopTick != 0)
	{
		g_recorder.WaitUntilFinished(5000);
	}
	StopSpeaking(nullptr, false);
	if (g_speechThread) WaitAndReleaseHandle(g_speechThread, 10000);
	if (g_speechStopEvent && !g_speechThread)
	{
		::CloseHandle(g_speechStopEvent);
		g_speechStopEvent = nullptr;
	}
	if (g_scaledFont)
	{
		::DeleteObject(g_scaledFont);
		g_scaledFont = nullptr;
	}
	if (SUCCEEDED(hrCom))
	{
		::CoUninitialize();
	}
	return 0;
}
