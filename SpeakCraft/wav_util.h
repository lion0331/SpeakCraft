#pragma once

#include <windows.h>
#include <mmreg.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace speakcraft
{
	struct PcmWavInfo
	{
		WAVEFORMATEX wf{};
		size_t dataOffset = 0;
		DWORD dataSize = 0;
	};

	// 解析 WAV 的 fmt / data 块，不再假设 PCM 一定紧跟在 44 字节头之后。
	inline bool ParsePcmWav(const std::vector<uint8_t>& wav, PcmWavInfo& info)
	{
		info = PcmWavInfo{}; // 解析失败或复用时不能残留上一次的 fmt/data 字段
		if (wav.size() < 12 ||
			std::memcmp(wav.data(), "RIFF", 4) != 0 ||
			std::memcmp(wav.data() + 8, "WAVE", 4) != 0)
		{
			return false;
		}
		auto rd16 = [&wav](size_t off) -> uint16_t {
			return static_cast<uint16_t>(wav[off] | (static_cast<uint16_t>(wav[off + 1]) << 8));
		};
		auto rd32 = [&wav](size_t off) -> uint32_t {
			return static_cast<uint32_t>(wav[off]) |
				(static_cast<uint32_t>(wav[off + 1]) << 8) |
				(static_cast<uint32_t>(wav[off + 2]) << 16) |
				(static_cast<uint32_t>(wav[off + 3]) << 24);
		};

		bool hasFmt = false;
		bool hasData = false;
		size_t pos = 12;
		while (pos + 8 <= wav.size())
		{
			const uint32_t declaredChunkSize = rd32(pos + 4);
			const bool isDataChunk = std::memcmp(wav.data() + pos, "data", 4) == 0;
			const size_t payload = pos + 8;
			const size_t avail = wav.size() - payload;
			uint32_t chunkSize = declaredChunkSize;
			if (chunkSize > avail)
			{
				// data 块被截断时不能静默当成完整音频播放/评测；其它块仍可容忍尾部截断。
				if (isDataChunk) return false;
				chunkSize = static_cast<uint32_t>(avail);
			}

			if (std::memcmp(wav.data() + pos, "fmt ", 4) == 0 && chunkSize >= 16)
			{
				WAVEFORMATEX wf = {};
				WORD formatTag = rd16(payload);
				if (formatTag == WAVE_FORMAT_EXTENSIBLE)
				{
					// WAVEFORMATEXTENSIBLE：cbSize 必须至少覆盖 22 字节扩展，且 SubFormat 必须是 PCM GUID。
					if (chunkSize < 40 || rd16(payload + 16) < 22) return false;
					static const uint8_t kPcmSubFormat[16] = {
						0x01, 0x00, 0x00, 0x00,
						0x00, 0x00,
						0x10, 0x00,
						0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
					};
					if (std::memcmp(wav.data() + payload + 24, kPcmSubFormat, sizeof(kPcmSubFormat)) != 0)
						return false;
					formatTag = WAVE_FORMAT_PCM; // 规范化后按普通 PCM 播放/放大
				}
				wf.wFormatTag = formatTag;
				wf.nChannels = rd16(payload + 2);
				wf.nSamplesPerSec = rd32(payload + 4);
				wf.nAvgBytesPerSec = rd32(payload + 8);
				wf.nBlockAlign = rd16(payload + 12);
				wf.wBitsPerSample = rd16(payload + 14);
				wf.cbSize = 0;
				info.wf = wf;
				hasFmt = true;
			}
			else if (isDataChunk)
			{
				info.dataOffset = payload;
				info.dataSize = chunkSize;
				hasData = true;
			}

			size_t next = payload + static_cast<size_t>(chunkSize) + (chunkSize & 1u);
			if (next <= pos) break;
			pos = next;
			if (hasFmt && hasData) break;
		}

		if (!hasFmt || !hasData || info.dataSize == 0) return false;
		if (info.wf.wFormatTag != WAVE_FORMAT_PCM) return false;
		if (info.wf.nChannels == 0 || info.wf.nSamplesPerSec == 0) return false;
		if (info.wf.wBitsPerSample != 8 && info.wf.wBitsPerSample != 16 &&
			info.wf.wBitsPerSample != 24 && info.wf.wBitsPerSample != 32)
		{
			return false;
		}
		if (info.wf.nBlockAlign == 0)
		{
			const uint32_t expectedBlockAlign =
				static_cast<uint32_t>(info.wf.nChannels) * info.wf.wBitsPerSample / 8;
			if (expectedBlockAlign == 0 || expectedBlockAlign > 0xFFFF) return false;
			info.wf.nBlockAlign = static_cast<WORD>(expectedBlockAlign);
		}
		else
		{
			const uint32_t expectedBlockAlign =
				static_cast<uint32_t>(info.wf.nChannels) * info.wf.wBitsPerSample / 8;
			if (expectedBlockAlign == 0 || expectedBlockAlign > 0xFFFF ||
				info.wf.nBlockAlign != expectedBlockAlign)
			{
				return false;
			}
		}
		// 每个完整采样帧必须占 nBlockAlign 字节；尾部残留半帧说明 WAV 已损坏。
		if (info.dataSize % info.wf.nBlockAlign != 0) return false;
		const uint64_t expectedByteRate =
			static_cast<uint64_t>(info.wf.nSamplesPerSec) * info.wf.nBlockAlign;
		if (expectedByteRate == 0 || expectedByteRate > 0xFFFFFFFFull) return false;
		if (info.wf.nAvgBytesPerSec == 0)
		{
			info.wf.nAvgBytesPerSec = static_cast<DWORD>(expectedByteRate);
		}
		else if (info.wf.nAvgBytesPerSec != expectedByteRate)
		{
			return false;
		}
		return info.dataOffset + info.dataSize <= wav.size();
	}
}