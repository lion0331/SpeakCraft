// ============================================================================
// SpeakCraft - Windows C++ 英语口语AI练习助手
// 纯 Win32 API + RC 资源，无 MFC/Qt/Electron，无第三方 DLL 依赖
// ============================================================================

#include <windows.h>
#include <commctrl.h>
#include <sapi.h>
#include <mmsystem.h>

#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>

#include "resource.h"
#include "audio_wasapi.h"
#include "base64.h"
#include "book_json.h"
#include "config_ini.h"
#include "eval_api.h"
#include "json.hpp"
#include "llm_api.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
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
	constexpr UINT_PTR kRecordPollTimer = 1;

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
	bool g_playingRecording = false;
	bool g_playStopRequested = false;
	std::vector<uint8_t> g_lastRecording;
	HANDLE g_playThread = nullptr;
	HANDLE g_playStopEvent = nullptr;
	HWND g_mainHwnd = nullptr;

	ISpVoice* g_pVoice = nullptr;

	INT_PTR CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
	void EndProcessing(HWND hwnd);
	void StopRecordPlayback(HWND hwnd);

	// SAPI 语音对象 CLSID（避免额外依赖 sapi.lib 中的 GUID 符号）
	const CLSID kCLSID_SpVoice = { 0x96749377, 0x3391, 0x11D2,
	 {0x9E, 0xE3, 0x00, 0xC0, 0x4F, 0x79, 0x73, 0x96} };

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
	};

	struct RecordingPlayParams
	{
		HWND hwnd = nullptr;
		std::vector<uint8_t> wav;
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
	bool g_mainLayoutReady = false;

	BOOL CALLBACK CaptureLayoutEnumProc(HWND child, LPARAM lParam)
	{
		auto* layout = reinterpret_cast<std::vector<ControlLayout>*>(lParam);
		RECT rc{};
		if (!::GetWindowRect(child, &rc)) return TRUE;
		HWND parent = ::GetParent(child);
		if (parent) ::MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&rc), 2);
		layout->push_back({child, rc});
		return TRUE;
	}

	void CaptureMainLayout(HWND hwnd)
	{
		g_mainLayout.clear();
		::GetClientRect(hwnd, &g_mainClientInit);
		if (g_mainClientInit.right <= 0 || g_mainClientInit.bottom <= 0) return;

		std::vector<ControlLayout> layout;
		::EnumChildWindows(hwnd, CaptureLayoutEnumProc, reinterpret_cast<LPARAM>(&layout));

		g_mainLayoutReady = !layout.empty();
		if (!g_mainLayoutReady) return;
		g_mainLayout.swap(layout);

		// 以初始窗口尺寸作为最小跟踪尺寸，避免被缩得太小。
		RECT wr{};
		::GetWindowRect(hwnd, &wr);
		g_minTrackSize.x = wr.right - wr.left;
		g_minTrackSize.y = wr.bottom - wr.top;
	}

	void ApplyMainLayout(HWND hwnd, int clientW, int clientH)
	{
		if (!g_mainLayoutReady) return;
		if (clientW <= 0 || clientH <= 0) return;
		if (g_mainClientInit.right <= 0 || g_mainClientInit.bottom <= 0) return;

		for (const auto& l : g_mainLayout)
		{
			if (!::IsWindow(l.hwnd)) continue;
			RECT rc{};
			rc.left = ::MulDiv(l.rc.left, clientW, g_mainClientInit.right);
			rc.top = ::MulDiv(l.rc.top, clientH, g_mainClientInit.bottom);
			rc.right = ::MulDiv(l.rc.right, clientW, g_mainClientInit.right);
			rc.bottom = ::MulDiv(l.rc.bottom, clientH, g_mainClientInit.bottom);
			::MoveWindow(l.hwnd, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, TRUE);
		}
	}

	// ---- 小工具函数 -----------------------------------------------------------

	void SetStatus(HWND hwnd, const std::wstring& text)
	{
		SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, text.c_str());
	}

	void UpdateUsage(HWND hwnd)
	{
		SetDlgItemTextW(hwnd, IDC_USAGE_STATIC, GetUsageText(g_limits).c_str());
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
	}

	// 朗读示范：支持再次点击停止；朗读结束后由 SAPI 通知自动复位按钮。
	void SpeakSentence(const std::wstring& text)
	{
		if (text.empty()) return;
		if (!g_pVoice)
		{
			HRESULT hrVoice = ::CoCreateInstance(kCLSID_SpVoice, nullptr, CLSCTX_ALL,
				__uuidof(ISpVoice), reinterpret_cast<void**>(&g_pVoice));
			(void)hrVoice;
			if (g_pVoice)
			{
				// 朗读自然结束时由 SAPI 向主窗口投递 WM_APP_SPEECH_DONE。
				g_pVoice->SetNotifyWindowMessage(g_mainHwnd, WM_APP_SPEECH_DONE, 0, 0);
				ULONGLONG interest = SPFEI(SPEI_END_INPUT_STREAM);
				g_pVoice->SetInterest(interest, interest);
			}
		}
		if (!g_pVoice)
		{
			if (g_mainHwnd) SetStatus(g_mainHwnd, L"语音引擎初始化失败，无法朗读。");
			return;
		}

		if (g_speaking)
		{
			g_pVoice->Speak(L"", SPF_PURGEBEFORESPEAK | SPF_ASYNC, nullptr);
			g_speaking = false;
			if (g_mainHwnd)
			{
				SetDlgItemTextW(g_mainHwnd, IDC_PLAY_BUTTON, L"朗读示范");
				SetStatus(g_mainHwnd, L"已停止朗读。");
			}
			return;
		}

		// 播放示范朗读前，先停止正在播放的当前录音，避免两个声音叠加。
		if (g_playingRecording)
		{
			StopRecordPlayback(g_mainHwnd);
		}

		g_speaking = true;
		if (g_mainHwnd)
		{
			SetDlgItemTextW(g_mainHwnd, IDC_PLAY_BUTTON, L"停止朗读");
			SetStatus(g_mainHwnd, L"正在朗读示范…（再次点击可停止）");
		}
		g_pVoice->Speak(text.c_str(), SPF_ASYNC | SPF_PURGEBEFORESPEAK, nullptr);
	}

	// 停止播放当前录音（内部使用；不修改状态栏文案）。
	void StopRecordPlayback(HWND hwnd)
	{
		if (!g_playingRecording && !g_playThread) return;

		g_playStopRequested = true;
		if (g_playStopEvent) ::SetEvent(g_playStopEvent);

		if (g_playThread)
		{
			::WaitForSingleObject(g_playThread, 3000);
			::CloseHandle(g_playThread);
			g_playThread = nullptr;
		}

		g_playingRecording = false;
		if (hwnd)
		{
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
		}
	}

	DWORD WINAPI RecordingPlayThread(LPVOID lp)
	{
		auto* p = static_cast<RecordingPlayParams*>(lp);
		HWND hwnd = p->hwnd;
		std::vector<uint8_t> wav = std::move(p->wav);
		delete p;

		auto postError = [hwnd](const wchar_t* msg) {
			PostMessageW(hwnd, WM_APP_RECORD_PLAY_ERROR, 0,
				reinterpret_cast<LPARAM>(new std::wstring(msg)));
			};

		if (wav.size() <= 44 ||
			std::memcmp(wav.data(), "RIFF", 4) != 0 ||
			std::memcmp(wav.data() + 8, "WAVE", 4) != 0)
		{
			postError(L"录音数据无效，无法播放。");
			return 0;
		}

		// 本项目录音固定为 16000Hz / 16bit / 单声道 PCM。
		WAVEFORMATEX wf = {};
		wf.wFormatTag = WAVE_FORMAT_PCM;
		wf.nChannels = 1;
		wf.nSamplesPerSec = 16000;
		wf.wBitsPerSample = 16;
		wf.nBlockAlign = 2;
		wf.nAvgBytesPerSec = 32000;
		wf.cbSize = 0;

		HWAVEOUT hWaveOut = nullptr;
		MMRESULT mmr = ::waveOutOpen(&hWaveOut, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL);
		if (mmr != MMSYSERR_NOERROR)
		{
			wchar_t buf[96] = {};
			_snwprintf_s(buf, _TRUNCATE, L"打开音频输出设备失败（错误码 %u）。", mmr);
			postError(buf);
			return 0;
		}

		WAVEHDR hdr = {};
		hdr.lpData = reinterpret_cast<LPSTR>(wav.data() + 44);
		hdr.dwBufferLength = static_cast<DWORD>(wav.size() - 44);

		mmr = ::waveOutPrepareHeader(hWaveOut, &hdr, sizeof(hdr));
		if (mmr != MMSYSERR_NOERROR)
		{
			::waveOutClose(hWaveOut);
			wchar_t buf[96] = {};
			_snwprintf_s(buf, _TRUNCATE, L"准备播放缓冲区失败（错误码 %u）。", mmr);
			postError(buf);
			return 0;
		}

		mmr = ::waveOutWrite(hWaveOut, &hdr, sizeof(hdr));
		if (mmr != MMSYSERR_NOERROR)
		{
			::waveOutUnprepareHeader(hWaveOut, &hdr, sizeof(hdr));
			::waveOutClose(hWaveOut);
			wchar_t buf[96] = {};
			_snwprintf_s(buf, _TRUNCATE, L"播放录音失败（错误码 %u）。", mmr);
			postError(buf);
			return 0;
		}

		// 轮询 WHDR_DONE，同时检查停止事件。避免 CALLBACK_EVENT 的复杂状态机。
		bool stopped = false;
		for (;;)
		{
			if (::WaitForSingleObject(g_playStopEvent, 20) == WAIT_OBJECT_0)
			{
				stopped = true;
				::waveOutReset(hWaveOut); // 立即归还缓冲区并停止播放
				break;
			}
			if (hdr.dwFlags & WHDR_DONE)
			{
				break;
			}
		}

		::waveOutUnprepareHeader(hWaveOut, &hdr, sizeof(hdr));
		::waveOutClose(hWaveOut);

		if (!stopped)
		{
			PostMessageW(hwnd, WM_APP_RECORD_PLAY_DONE, 0, 0);
		}
		return 0;
	}

	// 播放当前录音：再次点击停止；播放完成后自动复位按钮。
	void TogglePlayRecording(HWND hwnd)
	{
		if (g_playingRecording)
		{
			StopRecordPlayback(hwnd);
			SetStatus(hwnd, L"已停止播放录音。");
			return;
		}

		if (g_lastRecording.size() <= 44)
		{
			SetStatus(hwnd, L"暂无可播放的录音，请先录音。");
			return;
		}

		// 播放录音前，先停止示范朗读，避免声音叠加。
		if (g_speaking && g_pVoice)
		{
			g_pVoice->Speak(L"", SPF_PURGEBEFORESPEAK | SPF_ASYNC, nullptr);
			g_speaking = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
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

		auto* p = new RecordingPlayParams();
		p->hwnd = hwnd;
		p->wav = g_lastRecording; // 拷贝，避免播放期间被修改。
		g_playThread = ::CreateThread(nullptr, 0, RecordingPlayThread, p, 0, nullptr);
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

	void OnBookChanged(HWND hwnd)
	{
		g_currentBook = GetSelectedBook(hwnd);
		PopulateLessons(hwnd);
		g_currentLesson = GetSelectedLesson(hwnd);
		g_sentenceIndex = 0;
		ShowCurrentSentence(hwnd);
	}

	void OnLessonChanged(HWND hwnd)
	{
		g_currentLesson = GetSelectedLesson(hwnd);
		g_sentenceIndex = 0;
		ShowCurrentSentence(hwnd);
	}

	void Navigate(HWND hwnd, int delta)
	{
		size_t count = g_books.SentenceCount(g_currentBook, g_currentLesson);
		if (count == 0) return;
		if (delta < 0)
		{
			g_sentenceIndex = (g_sentenceIndex == 0) ? (count - 1) : (g_sentenceIndex - 1);
		}
		else
		{
			g_sentenceIndex = (g_sentenceIndex + 1) % count;
		}
		ShowCurrentSentence(hwnd);
	}

	void NavigateRandom(HWND hwnd)
	{
		size_t count = g_books.SentenceCount(g_currentBook, g_currentLesson);
		if (count == 0) return;
		g_sentenceIndex = static_cast<size_t>(std::rand()) % count;
		ShowCurrentSentence(hwnd);
	}

	// ---- TTS ------------------------------------------------------------------

	void OnPlayClicked(HWND hwnd)
	{
		std::wstring sentence;
		if (g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, sentence))
		{
			SpeakSentence(sentence);
		}
	}

	// ---- 点评文本美化 ---------------------------------------------------------

	std::wstring ReplaceAll(std::wstring s, const std::wstring& from, const std::wstring& to)
	{
		if (from.empty()) return s;
		size_t pos = 0;
		while ((pos = s.find(from, pos)) != std::wstring::npos)
		{
			s.replace(pos, from.size(), to);
			pos += to.size();
		}
		return s;
	}

	// 将大模型返回的 Markdown 式文本转换为适合普通编辑框显示的简洁排版。
	std::wstring BeautifyFeedback(const std::wstring& raw)
	{
		std::wstring out;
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

			// 去掉普通编辑框无法渲染的 Markdown 强调/代码符号。
			line = ReplaceAll(line, L"**", L"");
			line = ReplaceAll(line, L"__", L"");
			line = ReplaceAll(line, L"`", L"");

			// 无序列表符号统一为圆点。
			if (line.rfind(L"- ", 0) == 0 || line.rfind(L"* ", 0) == 0 || line.rfind(L"+ ", 0) == 0)
			{
				line = L"• " + line.substr(2);
			}

			if (!first) out += L"\r\n";
			first = false;
			out += line;
		}
		return out.empty() ? raw : out;
	}

	// ---- 后台处理 -------------------------------------------------------------

	std::wstring BuildPrompt(const std::wstring& refText, const std::string& evalJson)
	{
		std::wstring json = nlohmann::utf8_to_wide(evalJson);
		return L"你是专业新概念英语口语老师。\n"
			L"标准练习句子：【" + refText + L"】\n"
			L"用户口语评测数据JSON：【" + json + L"】\n"
			L"请输出：\n"
			L"1. 本次口语整体评分与简短总结\n"
			L"2. 精准指出错读、漏读、重读问题\n"
			L"3. 发音、连读、语调改进建议\n"
			L"4. 给出更地道的口语表达版本\n"
			L"5. 输出下一句新概念练习句子\n"
			L"请使用纯文本输出，不要使用 Markdown 标记（如 #、*、**、`），每项用数字序号开头。\n"
			L"输出简洁、适合英语口语学习，不要废话。";
	}

	std::wstring BuildWordsText(const EvalResult& er)
	{
		if (er.words.empty()) return L"（无逐词数据）";
		std::wstring s;
		for (size_t i = 0; i < er.words.size() && i < 24; ++i)
		{
			const EvalWord& w = er.words[i];
			const wchar_t* tag = L"";
			if (w.matchTag == 0) tag = L"正确";
			else if (w.matchTag == 1) tag = L"漏读";
			else if (w.matchTag == 2) tag = L"错读";
			wchar_t buf[128] = {};
			_snwprintf_s(buf, _TRUNCATE, L"%s(%.0f·%s) ", w.word.c_str(), w.accuracy, tag);
			s += buf;
		}
		return s;
	}

	void PostStatus(HWND hwnd, const std::wstring& text)
	{
		PostMessageW(hwnd, WM_APP_STATUS, 0, (LPARAM) new std::wstring(text));
	}

	DWORD WINAPI ProcessThread(LPVOID lp)
	{
		auto* p = static_cast<ProcessParams*>(lp);

		if (p->freeMode)
		{
			// 副模式：自由口语对话（多模态音频，手动开启，默认关闭）
			if (!TryConsumeLlm())
			{
				PostMessageW(p->hwnd, WM_APP_CHAT_RESULT, 0,
					(LPARAM) new ChatFlowResult{ false, L"今日大模型调用次数已达上限，请明天再试。", L"" });
				delete p;
				return 0;
			}
			PostStatus(p->hwnd, L"正在调用多模态大模型进行口语对话…");
			std::string b64 = base64::encode(std::string(
				reinterpret_cast<const char*>(p->wav.data()), p->wav.size()));
			std::wstring prompt = L"你是英语口语陪练老师。请针对用户刚才说的英语内容进行："
				L"纠音、语法纠错、更地道表达建议，并用简短自然的方式继续对话。"
				L"请先用中文给出简洁点评，再给出英文回复。";
			LlmResult r = AskAudio(g_llm, prompt, b64);
			if (r.success)
			{
				PostMessageW(p->hwnd, WM_APP_CHAT_RESULT, 0,
					(LPARAM) new ChatFlowResult{ true, L"", r.content });
			}
			else
			{
				PostMessageW(p->hwnd, WM_APP_CHAT_RESULT, 0,
					(LPARAM) new ChatFlowResult{ false, r.error, L"" });
			}
			delete p;
			return 0;
		}

		// 主模式：课文跟读（评测 API + 纯文本大模型点评，极低成本）
		if (!TryConsumeEval())
		{
			PostMessageW(p->hwnd, WM_APP_EVAL_RESULT, 0,
				(LPARAM) new EvalFlowResult{ false, L"今日口语评测次数已达上限，请明天再试或到设置中调高上限。" });
			delete p;
			return 0;
		}

		PostStatus(p->hwnd, L"正在调用口语评测接口…");
		EvalResult er = EvaluateSpeech(g_eval, g_eval.appId, p->refText, p->wav);
		if (!er.success)
		{
			PostMessageW(p->hwnd, WM_APP_EVAL_RESULT, 0,
				(LPARAM) new EvalFlowResult{ false, er.error });
			delete p;
			return 0;
		}

		// 评测完成，立即把评分推送到界面，不等待大模型点评。
		{
			auto* score = new EvalScoreResult();
			score->ok = true;
			score->total = er.totalScore;
			score->acc = er.accuracy;
			score->flu = er.fluency;
			score->comp = er.completeness;
			score->wordsText = BuildWordsText(er);
			PostMessageW(p->hwnd, WM_APP_EVAL_SCORE, 0, (LPARAM)score);
		}

		std::wstring feedback;
		if (!g_llm.feedbackEnabled)
		{
			// 用户已在设置中关闭 AI 教学点评：不调用大模型，也不消耗额度。
			feedback = L"（已关闭 AI 教学点评，可在“设置”中重新开启。）";
		}
		else
		{
			PostStatus(p->hwnd, L"评测完成，正在生成 AI 教学点评…");

			if (!TryConsumeLlm())
			{
				feedback = L"（今日大模型调用次数已达上限，无法生成本次点评，请查看评分。）";
			}
			else
			{
				LlmResult lr = AskText(g_llm, BuildPrompt(p->refText, er.rawJson));
				feedback = lr.success ? lr.content : (L"AI 点评失败：" + lr.error);
			}
		}

		// 点评生成完毕后单独推送，更新点评区并恢复界面。
		PostMessageW(p->hwnd, WM_APP_EVAL_FEEDBACK, 0, (LPARAM) new std::wstring(std::move(feedback)));

		delete p;
		return 0;
	}

	void StartProcessing(HWND hwnd, std::vector<uint8_t> wav)
	{
		g_processing = true;
		EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_MODE_CHECK), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_SETTINGS_BUTTON), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_BOOK_COMBO), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_LESSON_COMBO), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_LLM_FEEDBACK_CHECK), FALSE);
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), FALSE);
		SetStatus(hwnd, L"处理中…");

		auto* p = new ProcessParams();
		p->hwnd = hwnd;
		p->wav = std::move(wav);
		p->freeMode = g_freeMode;
		if (!g_freeMode)
		{
			g_books.GetSentence(g_currentBook, g_currentLesson, g_sentenceIndex, p->refText);
		}

		HANDLE hThread = CreateThread(nullptr, 0, ProcessThread, p, 0, nullptr);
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
		SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"开始录音 (最长15秒)");
		EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_MODE_CHECK), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_SETTINGS_BUTTON), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_BOOK_COMBO), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_LESSON_COMBO), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_LLM_FEEDBACK_CHECK), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), !g_lastRecording.empty());
	}

	// ---- 录音按钮 -------------------------------------------------------------

	void FinalizeRecording(HWND hwnd)
	{
		KillTimer(hwnd, kRecordPollTimer);
		SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"开始录音 (最长15秒)");
		EnableWindow(GetDlgItem(hwnd, IDC_RECORD_BUTTON), TRUE);

		std::vector<uint8_t> wav = g_recorder.WavData();
		if (wav.size() <= 44)
		{
			std::wstring err = g_recorder.LastError();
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
		g_lastRecording = wav;
		EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), TRUE);
		StartProcessing(hwnd, std::move(wav));
	}

	void OnRecordClicked(HWND hwnd)
	{
		if (g_processing) return;

		if (!g_recorder.IsRecording())
		{
			// 开始新录音前，先停止正在播放的旧录音。
			if (g_playingRecording)
			{
				StopRecordPlayback(hwnd);
			}

			if (!g_recorder.Start(15))
			{
				MessageBoxW(hwnd, g_recorder.LastError().c_str(), L"录音失败", MB_ICONERROR);
				return;
			}
			SetDlgItemTextW(hwnd, IDC_RECORD_BUTTON, L"停止录音");
			EnableWindow(GetDlgItem(hwnd, IDC_PLAY_RECORD_BUTTON), FALSE);
			SetStatus(hwnd, L"录音中… 最长15秒，再次点击结束。");
			// 启动轮询定时器：录音线程结束（手动停止或15秒自动停止）后自动收尾
			SetTimer(hwnd, kRecordPollTimer, 100, nullptr);
		}
		else
		{
			// 停止录音：立即置停止信号，不阻塞 UI 线程。
			// 轮询定时器会在录音线程真正退出后调用 FinalizeRecording。
			g_recorder.Stop();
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
		std::wstring ready = L"已加载 " + std::to_wstring(loadedLessons) +
			L" 课。点击“开始录音”跟读，或勾选“自由对话”后自由口语练习。";
		SetStatus(hwnd, ready.c_str());
	}

	void HandleEvalScore(HWND hwnd, const EvalScoreResult& r)
	{
		if (!r.ok)
		{
			MessageBoxW(hwnd, r.error.c_str(), L"评测失败", MB_ICONWARNING);
			SetStatus(hwnd, L"评测失败，请检查密钥/网络后重试。");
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
		SetStatus(hwnd, L"评测完成，正在生成 AI 教学点评…");
	}

	void HandleEvalFeedback(HWND hwnd, const std::wstring& feedback)
	{
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, BeautifyFeedback(feedback).c_str());
		SetStatus(hwnd, L"完成。点击“朗读示范”可听标准发音。");
		UpdateUsage(hwnd);
	}

	void HandleChatResult(HWND hwnd, const ChatFlowResult& r)
	{
		if (!r.ok)
		{
			MessageBoxW(hwnd, r.error.c_str(), L"自由对话失败", MB_ICONWARNING);
			SetStatus(hwnd, L"自由对话失败，请检查模型配置。");
			return;
		}
		SetDlgItemTextW(hwnd, IDC_FEEDBACK_EDIT, BeautifyFeedback(r.feedback).c_str());
		SetStatus(hwnd, L"完成。");
		UpdateUsage(hwnd);
	}

	INT_PTR CALLBACK MainDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		switch (msg)
		{
		case WM_INITDIALOG:
			OnInitMain(hwnd);
			return TRUE;

		case WM_SIZE:
			if (wp != SIZE_MINIMIZED)
			{
				ApplyMainLayout(hwnd, LOWORD(lp), HIWORD(lp));
			}
			return TRUE;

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
				// 录音线程已退出（手动停止或15秒自动停止）则收尾
				if (!g_recorder.IsRecording())
				{
					FinalizeRecording(hwnd);
				}
			}
			return TRUE;

		case WM_COMMAND: {
			int id = LOWORD(wp);
			int code = HIWORD(wp);
			if (id == IDC_BOOK_COMBO && code == CBN_SELCHANGE)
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
				g_freeMode = (IsDlgButtonChecked(hwnd, IDC_MODE_CHECK) == BST_CHECKED);
				if (g_freeMode)
				{
					SetStatus(hwnd, L"自由对话模式已开启：使用多模态音频，费用较高，请注意用量。");
				}
				else
				{
					SetStatus(hwnd, L"已切回课文跟读模式（默认，极低费用）。");
				}
			}
			else if (id == IDC_LLM_FEEDBACK_CHECK)
			{
				g_llm.feedbackEnabled =
					(IsDlgButtonChecked(hwnd, IDC_LLM_FEEDBACK_CHECK) == BST_CHECKED);
				SaveConfig(g_eval, g_llm, g_limits);
				if (g_llm.feedbackEnabled)
				{
					SetStatus(hwnd, L"已开启 AI 教学点评：评测后自动生成点评。");
				}
				else
				{
					SetStatus(hwnd, L"已关闭 AI 教学点评：评测后仅显示评分。");
				}
			}
			else if (id == IDC_SETTINGS_BUTTON)
			{
				DialogBoxParamW(g_hInst, MAKEINTRESOURCEW(IDD_SETTINGS_DIALOG), hwnd,
					SettingsDlgProc, 0);
				UpdateUsage(hwnd);
			}
			return TRUE;
		}

		case WM_APP_STATUS: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			if (s)
			{
				SetDlgItemTextW(hwnd, IDC_STATUS_STATIC, s->c_str());
				delete s;
			}
			return TRUE;
		}
		case WM_APP_SPEECH_DONE:
			g_speaking = false;
			SetDlgItemTextW(hwnd, IDC_PLAY_BUTTON, L"朗读示范");
			if (!g_processing) SetStatus(hwnd, L"完成。点击“朗读示范”可听标准发音。");
			return TRUE;
		case WM_APP_RECORD_PLAY_DONE:
			// 播放自然结束：复位按钮和状态。
			g_playingRecording = false;
			if (g_playThread)
			{
				::WaitForSingleObject(g_playThread, 3000);
				::CloseHandle(g_playThread);
				g_playThread = nullptr;
			}
			SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
			if (!g_playStopRequested) SetStatus(hwnd, L"录音播放完成。");
			return TRUE;
		case WM_APP_RECORD_PLAY_ERROR: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			if (s)
			{
				g_playingRecording = false;
				if (g_playThread)
				{
					::WaitForSingleObject(g_playThread, 3000);
					::CloseHandle(g_playThread);
					g_playThread = nullptr;
				}
				SetDlgItemTextW(hwnd, IDC_PLAY_RECORD_BUTTON, L"播放录音");
				SetStatus(hwnd, *s);
				delete s;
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
			EndProcessing(hwnd);
			return TRUE;
		}
		case WM_APP_EVAL_SCORE: {
			// 即评即输：评测完成后立即显示分数，不等待大模型点评。
			auto* r = reinterpret_cast<EvalScoreResult*>(lp);
			if (r)
			{
				HandleEvalScore(hwnd, *r);
				delete r;
			}
			return TRUE;
		}
		case WM_APP_EVAL_FEEDBACK: {
			auto* s = reinterpret_cast<std::wstring*>(lp);
			if (s)
			{
				HandleEvalFeedback(hwnd, *s);
				delete s;
			}
			EndProcessing(hwnd);
			return TRUE;
		}
		case WM_APP_CHAT_RESULT: {
			auto* r = reinterpret_cast<ChatFlowResult*>(lp);
			if (r)
			{
				HandleChatResult(hwnd, *r);
				delete r;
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
			KillTimer(hwnd, kRecordPollTimer);
			if (g_playingRecording)
			{
				StopRecordPlayback(hwnd);
			}
			if (g_pVoice && g_speaking)
			{
				g_pVoice->Speak(L"", SPF_PURGEBEFORESPEAK | SPF_ASYNC, nullptr);
				g_speaking = false;
			}
			if (g_recorder.IsRecording())
			{
				g_recorder.Stop();
				g_recorder.WaitUntilFinished(5000);
			}
			EndDialog(hwnd, 0);
			return TRUE;
		}
		return FALSE;
	}

	// ---- 设置对话框 -----------------------------------------------------------

	void SaveSettings(HWND hwnd)
	{
		wchar_t buf[4096] = {};

		GetDlgItemTextW(hwnd, IDC_EVAL_KEY_EDIT, buf, 4096);
		g_eval.secretId = buf;
		GetDlgItemTextW(hwnd, IDC_EVAL_SECRET_EDIT, buf, 4096);
		g_eval.secretKey = buf;
		GetDlgItemTextW(hwnd, IDC_EVAL_APPID_EDIT, buf, 4096);
		g_eval.appId = buf;
		GetDlgItemTextW(hwnd, IDC_EVAL_ENDPOINT_EDIT, buf, 4096);
		g_eval.endpoint = buf;

		GetDlgItemTextW(hwnd, IDC_LLM_KEY_EDIT, buf, 4096);
		g_llm.apiKey = buf;
		GetDlgItemTextW(hwnd, IDC_LLM_ENDPOINT_EDIT, buf, 4096);
		g_llm.endpoint = buf;
		GetDlgItemTextW(hwnd, IDC_LLM_MODEL_EDIT, buf, 4096);
		g_llm.model = buf;

		LRESULT idx = SendDlgItemMessageW(hwnd, IDC_LLM_MODELTYPE_COMBO, CB_GETCURSEL, 0, 0);
		if (idx != CB_ERR)
		{
			auto data = SendDlgItemMessageW(hwnd, IDC_LLM_MODELTYPE_COMBO, CB_GETITEMDATA, idx, 0);
			if (data) g_llm.modelType = reinterpret_cast<const wchar_t*>(data);
		}

		int timeoutSec = GetDlgItemInt(hwnd, IDC_TIMEOUT_EDIT, nullptr, FALSE);
		if (timeoutSec <= 0) timeoutSec = 30;
		if (timeoutSec > 300) timeoutSec = 300;
		g_eval.timeoutMs = timeoutSec * 1000;
		g_llm.timeoutMs = timeoutSec * 1000;

		int evalLimit = GetDlgItemInt(hwnd, IDC_EVAL_LIMIT_EDIT, nullptr, FALSE);
		int llmLimit = GetDlgItemInt(hwnd, IDC_LLM_LIMIT_EDIT, nullptr, FALSE);
		if (evalLimit <= 0) evalLimit = 200;
		if (llmLimit <= 0) llmLimit = 50;
		if (evalLimit > 10000) evalLimit = 10000;
		if (llmLimit > 10000) llmLimit = 10000;
		g_limits.dailyEvalLimit = evalLimit;
		g_limits.dailyLlmLimit = llmLimit;

		SaveConfig(g_eval, g_llm, g_limits);
		MessageBoxW(hwnd, L"设置已保存到 exe 同级目录 SpeakCraft.ini", L"提示", MB_OK);
		EndDialog(hwnd, 0);
	}

	INT_PTR CALLBACK SettingsDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
	{
		switch (msg)
		{
		case WM_INITDIALOG: {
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
			int sel = 0;
			for (int i = 0; i < 3; ++i)
			{
				LRESULT itemIdx = SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)labels[i]);
				SendMessageW(cb, CB_SETITEMDATA, itemIdx, (LPARAM)values[i]);
				if (g_llm.modelType == values[i]) sel = i;
			}
			SendMessageW(cb, CB_SETCURSEL, sel, 0);

			SetDlgItemInt(hwnd, IDC_EVAL_LIMIT_EDIT, g_limits.dailyEvalLimit, FALSE);
			SetDlgItemInt(hwnd, IDC_LLM_LIMIT_EDIT, g_limits.dailyLlmLimit, FALSE);
			SetDlgItemInt(hwnd, IDC_TIMEOUT_EDIT, g_eval.timeoutMs / 1000, FALSE);
			SetDlgItemTextW(hwnd, IDC_USAGE_SETTINGS_STATIC, GetUsageText(g_limits).c_str());
			return TRUE;
		}

		case WM_COMMAND:
			if (LOWORD(wp) == IDC_SAVE_BUTTON)
			{
				SaveSettings(hwnd);
			}
			else if (LOWORD(wp) == IDC_CANCEL_BUTTON)
			{
				EndDialog(hwnd, 0);
			}
			return TRUE;
		}
		return FALSE;
	}

	// ---- 教材目录搜索（兼容多种运行位置） --------------------------------------

	std::wstring GetCurrentDir()
	{
		wchar_t cwd[MAX_PATH] = {};
		::GetCurrentDirectoryW(MAX_PATH, cwd);
		return cwd;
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
		std::wstring foundDir;
		std::vector<std::wstring> candidates = BuildBookCandidates();

		for (const auto& dir : candidates)
		{
			if (!DirHasJson(dir)) continue;
			if (g_books.LoadFromDirectory(dir))
			{
				foundDir = dir;
				break;
			}
		}
		return foundDir;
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

	// 在创建任何窗口前声明系统 DPI 感知，避免高分屏下被系统按位图拉伸导致文字模糊。
	::SetProcessDPIAware();

	std::srand(static_cast<unsigned>(::GetTickCount64()));

	HRESULT hrCom = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	(void)hrCom;

	INITCOMMONCONTROLSEX icc = {};
	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES;
	::InitCommonControlsEx(&icc);

	LoadConfig(g_eval, g_llm, g_limits);

	// 教材路径：自动搜索多个候选目录（exe 同级 /books、VS 调试工作目录、项目目录等）
	std::wstring loadedDir = TryLoadBooks();
	(void)loadedDir;

	if (g_books.Lessons().empty())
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

	DialogBoxParamW(hInstance, MAKEINTRESOURCEW(IDD_MAIN_DIALOG), nullptr, MainDlgProc, 0);

	if (g_playingRecording)
	{
		StopRecordPlayback(nullptr);
	}
	if (g_playStopEvent)
	{
		::CloseHandle(g_playStopEvent);
		g_playStopEvent = nullptr;
	}
	if (g_recorder.IsRecording())
	{
		g_recorder.Stop();
		g_recorder.WaitUntilFinished(5000);
	}
	if (g_pVoice)
	{
		g_pVoice->Release();
		g_pVoice = nullptr;
	}
	::CoUninitialize();
	return 0;
}
